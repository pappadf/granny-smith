# Object Model

This document describes the typed object model in `src/core/object/`. The
object model is the single substrate that the shell, the JavaScript / WASM
bridge, scripts, the machine-configuration layer, and the inspector UI all
sit on. Adding a new emulator subsystem, exposing it to scripts, wiring it
into the web frontend, and giving it tab completion is one act, not four.

## 1. Responsibilities & design

The object model is one tree. Every emulator subsystem exposes its state
and operations through a class descriptor, and every caller — the shell,
the JavaScript bridge, an integration script, the inspector panel — walks
the same tree, observes the same types and sees the same errors. There is
no shadow API: argument parsing, error reporting, response shaping and
completion all come from the declarations, so an operation is added once
and every surface has it.

### 1.1 Why the doc avoids enumerating classes

The set of classes, the attributes inside each class, and the exact
method signatures change as subsystems grow features. Listing them in
this document would produce a snapshot that begins rotting on the
first commit. The substrate, the path forms, the lifecycle invariants,
and the bridges are stable; those are what this document covers.

To see what's actually exposed at any given moment, walk the tree:

```
objects                       # children of the root
attributes machine.cpu        # all readable/writable attributes on the CPU
methods machine.scsi.bus      # all callable methods on the SCSI bus
help machine.cpu.pc           # the doc string declared on the member
```

Those four root methods are themselves part of the object model, so
they reflect the live state of the running emulator, not a doc
written months ago.

## 2. Key types & files

| File | Purpose |
|------|---------|
| [object.h](../../../../src/core/object/object.h) | Core contract: classes, members, objects, nodes, path resolution |
| [object.c](../../../../src/core/object/object.c) | Substrate implementation (tree topology, resolver, validation, invalidators) |
| [value.h](../../../../src/core/object/value.h) | Tagged-union `value_t` used at every boundary |
| [value.c](../../../../src/core/object/value.c) | Value lifetime and conversions |
| [value_format.h](../../../../src/core/object/value_format.h) | The one value renderer (`value_format`), in the modes the terminal, `${…}`, cells and JSON use |
| [json_value.c](../../../../src/core/object/json_value.c) | The JSON reader into `value_t` |
| [byte_store.h](../../../../src/core/object/byte_store.h) | Shared `dump`/`snapshot` methods over a device's byte store (NVRAM, PRAM) |
| [check_facts.h](../../../../src/core/object/check_facts.h) | The checkpoint consistency facts behind `check_invariant_t` (out of `object.h`: only the build and restore engines and the classes that emit facts need them) |
| [object_order.h](../../../../src/core/object/object_order.h) | The display weights of the root's and the machine node's children |
| [parse.c](../../../../src/core/object/parse.c) | The literal parser (one integer grammar for literals and path indices) and the keyword / reserved-word table |
| [gs_lua.c](../../../../src/core/lua/gs_lua.c) | The Lua bridge: node proxies, value conversions, the `gs` library, `F"…"` templates ([lua.md](../lua/lua.md)) |
| [alias.h](../../../../src/core/object/alias.h) | Two-tier `$name` alias table (built-in + user) |
| [alias_class.c](../../../../src/core/object/alias_class.c) | The `shell.alias` class (`add`/`remove`/`list`) over that table |
| [api.h](../../../../src/core/object/api.h) | Public C entry point (`object_eval` — single dispatch for reads, writes, calls, schema, completion, and shell-line input) |
| [meta.h](../../../../src/core/object/meta.h) | The synthetic `meta` class (`<path>.meta.*` introspection; completion is `shell.complete`) |
| [usage.c](../../../../src/core/object/usage.c) | Usage text for any path (`help`, `shell.usage`) |
| [lint.c](../../../../src/core/object/lint.c) | The member-doc lint behind `shell.lint_members` |
| [shell_class.c](../../../../src/core/shell/shell_class.c) | The `shell` class (`shell.run`, `shell.eval`, `shell.complete`, `shell.expand`, `shell.script_run`, `shell.interrupt`, `shell.prompt`/`running`/`vars`; aliases live on its `shell.alias` child: `add`/`remove`/`list`) |
| [root.c](../../../../src/core/object/root.c) | The `emu` root class and `root_init`, which attaches the process singletons |

### 2.1 Core concepts

#### 2.1.1 Values are typed and self-describing

Every value crossing an object-model boundary is a `value_t` — a tagged
union with a discriminator (`VK_NONE` / `VK_BOOL` / `VK_INT` / `VK_UINT` /
`VK_FLOAT` / `VK_STRING` / `VK_BYTES` / `VK_ENUM` / `VK_LIST` / `VK_MAP` /
`VK_OBJECT` / `VK_ERROR`), a width hint for fixed-size integers, and display
flags (`VFLAG_HEX`, `VFLAG_BIN`, `VFLAG_PATH`). Errors are
in-band: a `value_t` of kind `VK_ERROR` carries a string message rather
than relying on a separate return channel or out-pointer.

An attribute is read one way, `object_attr_get`: its getter, then the
member's `presentation_flags` merged onto the value.  `node_get` and the
REPL's object and list tables all go through it, so a getter returns a
plain value and never sets a flag its member declares.

Ownership is single-owner: the receiver of a `value_t` owns it and
must call `value_free` (which is safe on every kind, including the
inline ones). Heap-owning kinds (`VK_STRING`, `VK_BYTES`, `VK_ERROR`,
`VK_LIST` and `VK_MAP` recursively) `strdup` their inputs at construction
time, so there is no borrowed-string path to confuse callers.

`VK_MAP` is the keyed sibling of `VK_LIST`: an insertion-ordered sequence
of unique `{key → value}` entries with heap-owned keys and recursively
owned values. Map-shaped method results (`catalog.profile`,
`machine.rom.identify`, `machine.debug.frame`, `meta.method_info`, …) return it
directly; the gsEval bridge serialises it as a JSON object exactly once
(the browser receives a native object, never a JSON string to re-parse).
Methods build maps with the `val_map_new` / `val_map_put` /
`val_map_finish` builder and read them with `value_map_get`. In Lua a map
is a table that keeps the tree's insertion order; a `${…}` template (and
`gs.str`) renders it as compact canonical JSON, so
`print(F"${catalog.profile('se30')}")` emits machine-parseable text.

A method's UI metadata (`meta.method_info(name)`, and each method entry of
`meta.members()`) carries four flags from `ui_flags`: `destructive`,
`mutate`, `hidden` and `io`. `io` (`MM_IO`) marks a method that may take
long: its cost is the size of a file rather than of the machine. Most run
as an I/O job (`files.cp`, `files.mv`, `files.rm`, `files.archive.extract`,
`image.export`, …): it answers when the work ends, reports progress
(`EVT_PROGRESS`), and a cancel of its request stops it between chunks (see
[`../../guide/web.md`](../../../guide/web.md), "I/O jobs"). A few
(`files.identify`, `files.path_compare`, `files.find_media`,
`files.partmap`, `files.download`) are only marked, and answer when done.

Display flags follow the value: an unsigned attribute declared with
`VFLAG_HEX` emits values that the JSON encoder serialises as
`"0x12345678"` (a signed `VK_INT` stays a bare JSON number, so a NuBus
slot number reaches the page as `14`); the shell formatter prints both
in hex (a signed value as its two's-complement pattern at its width); the inspector panel renders them
the same way. Each layer reads the intent off the value, not off the
attribute, so passing a `machine.cpu.pc` reading through a function still
formats correctly.

#### 2.1.2 Classes describe what a node can do

A `class_desc_t` is a static description with a name and a member
table. Each `member_t` is one of three kinds:

- **`MK_ATTR`** — a typed attribute with a getter and (optionally) a
  setter. The attribute slot declares the value's kind, optional
  `width` (1/2/4/8 for sized integers), optional `enum_values` table,
  and slot flags (`OBJ_ARG_NONEMPTY`, `OBJ_ARG_STRICT_KIND`). Setters
  whose input fails those constraints are short-circuited by the
  framework with a uniform error before the body runs. An attribute
  is read-only exactly when it has no setter (`member_is_readonly`);
  `node_set` rejects it cleanly. A member's `flags` hold only its
  visibility category (`M_CAT_*`). Each member has a per-member `user_data` pointer so
  dispatchers shared across many attributes (the 471-entry
  `mac.globals` is one such case) recover their context from the
  member descriptor instead of via lookup tables.

  `user_data` answers *"which member am I?"*. It is the wrong tool for
  *"which instance am I?"* — that is what `object_new`'s
  `instance_data` is for, and it is per-object. Sibling objects of the
  same class (`scc.a` and `scc.b`, say) should each carry their own
  instance pointer and share one member table; encoding the instance in
  `user_data` forces a second table per sibling, which then has to be
  kept in step by hand.

  A node that holds **per-machine state should be built and destroyed with
  the machine**, not registered once at `core_init`. `machine` itself is a
  long-lived container whose children come and go, so both shapes appear
  under it, and the distinction is not cosmetic: a process-lifetime node
  cannot own a scheduler source, because the scheduler does not outlive the
  machine. `machine.input.keyboard` was a facade for that reason and its
  `type()` could only reach a machine that had an `adb_t` to borrow a
  source from; it is per-machine now (`host_input.c`), and so is the whole
  `machine.input` node with its `keyboard` and `mouse`: the data of all three
  is the machine's `host_input_t`, which owns the typing queue.

  `machine.input` is also the one node whose **path and label part ways by
  machine**. The path is the machine-independent spelling of "the keyboard
  and the mouse" and is `input` on every model; a Plus and a Lisa have no ADB
  bus, and a device list is read as what the machine contains. So the node
  is labelled when it is built (`host_input_init`): "ADB" where there is an
  ADB bus (role `adb`), the input controller's label where the machine has
  one (role `input_controller`, `host_input_ops_t.label`: the Lisa's
  "COPS"), and "Keyboard & Mouse" otherwise — a Plus. Its doc follows
  the same rule. With no machine there is no `machine.input`.
- **`MK_METHOD`** — a callable taking declared `arg_decl_t` parameters
  and returning a `value_t`. Each parameter declares its kind,
  optional `width`, optional `enum_values`, optional `default_value`
  (or, for a default that is computed, a `default_doc`), a doc string,
  and per-slot flags (`OBJ_ARG_OPTIONAL`, `OBJ_ARG_REST`,
  `OBJ_ARG_NONEMPTY`, `OBJ_ARG_STRICT_KIND`). The framework validates
  argv against this declaration before invoking the body (see
  *Typed dispatch validation* below) and the completer reads the
  same metadata for argument-position suggestions.
- **`MK_CHILD`** — a child object. Children are either *named* (a fixed
  name with its own class, attached or handed out by `lookup`) or a
  *collection's entries* (`child.collection`, see below). Collections are
  how `machine.debug.breakpoints[7]` and `machine.floppy.drive[0]` work without
  the framework needing to know a collection's storage shape.

Callback bodies are written with `DEF_GETTER(name)`, `DEF_SETTER(name)`
and `DEF_METHOD(name)`, which spell the three signatures with the
parameters a body may leave unused marked so.

Member tables are static `const`. The framework walks them linearly
for resolution, completion, and help; no string lookup tables are
maintained at runtime.

#### 2.1.3 Collections and entries

Every collection has one shape: a **container node** (`machine.floppy.drive`,
`machine.debug.breakpoints`, `files.mounts`, `machine.debug.logpoints`) whose class has one
member naming a **collection descriptor**, `collection_desc_t`
(`OBJ_ENTRIES(&desc, doc)`, the member called `entries`). The descriptor
says how entries are handed out: its `entry` class, and `by_index`
(`get(i)` for each index in `[0, slots)`, NULL for a hole, or `next(prev)`
for ids with no fixed bound) and/or `by_key` (`lookup(key)` and a
`next_key(prev)` iterator over the live keys). Indices are sparse and
stable: a new entry takes max-index-ever + 1 and removed ids are never
reused. A collection may be both (`appletalk.afp.volumes`). A class has at
most one collection member, and that member is what makes a node a
container (`class_collection`): meta, lint, completion and `count` read the
descriptor, never member names. A container answers `count` with its live
entries unless it declares a `count` of its own. Collection verbs (`add`,
`clear`, `find`) live on the container; a container with nothing but its
entries (and perhaps a verb or two) is built from the descriptor alone by
`object_collection_new`, which reads its `name`, `doc`, `entries_doc` and
`verbs`. Paths address entries as `drive[0]`, `slot[9]` or
`events["version"]`; keys are short identifiers, `[A-Za-z0-9_.-]{1,63}`
(`object_valid_key`).

Entries, and lookup-backed named children such as `drive[n].image` and
`device[n].image`, are handed out by callbacks and never attached, so they
have no parent of their own. They get a **logical parent**
(`object_set_logical_parent(obj, parent, name, index, key)`): a
non-owning back-link (never cascade-deleted, cleared if the parent is freed
first) that gives the entry its path — `<parent>.<name>`, `<parent>[<index>]`
or `<parent>["<key>"]` — as `meta.path` and the bridge report it. The
resolver adopts any callback-backed child that was not registered the first
time it hands one out (`object_entry_at`, `object_entry_by_key`,
`object_named_child`), so a missed registration costs nothing but the path
before first use. A reference to another object is not a child at all but
an attribute's value (`machine.screen.source`): it prints as the object's
own path, and no path continues through it.

A module whose entries are objects of their own keeps them in an **entry
cache**, `object_cache_t`: entries made on first use by index
(`object_cache_at`) or key (`object_cache_key`), each linked to the
container whenever it is set (`object_cache_set_parent`, before or after),
each knowing its index (`object_entry_index`); `object_cache_sweep` frees
the entries whose record is gone and `object_cache_clear` frees the rest
with any attached subtree.

#### 2.1.4 The root

The root's children, in their fixed order (`object_set_order`, with the
weights named in `src/core/object/object_order.h`), fall in three domains:

| Order | Node | Domain | Holds |
|---|---|---|---|
| 0 | `machine` | machine | the emulated computer that exists now |
| 20 | `checkpoint` | emulator | save / load / snapshot |
| 21 | `pacing` | emulator | the host's pacing setting (`mode`, `speed`, `min_speed`, `max_speed`), there with or without a machine; advanced |
| 22 | `predecode` | emulator | the predecoded executors' switch (`enabled`), tuning (`elide`, `pool_cap`, the thrash rule), counters and `hist` ([predecode.md](../cpu/predecode.md)); advanced |
| 23 | `jit` | emulator | the PowerPC translation tier's switch (`enabled`), tuning, counters and `trace` ([ppc_jit.md](../cpu/ppc/ppc_jit.md)); `available` is 0 in native builds; advanced |
| 24 | `recorder` | emulator | the screen and sound to a lossless `.mkv` on the guest's clock: `start`, `stop`, `rate`, `audio`, … ([record.md](../record/record.md)) |
| 30 | `files` | emulator | host files and disk images (`ls`, `cp`, `create`, …, `download`), `files.mounts[n]` (the image-VFS auto-mount cache, indexed by a never-reused mount serial; `find(path)`, `[n].unmount()`), `files.archive` |
| 50 | `log` | emulator | `log.set(class=\|role=\|path=, level=, stdout=, file=, format=, ts=, pc=)`, `log.filter(path)`, `log.levels(all)`, `log.events`, `log.classes`, `log.roles`, `log.epoch` |
| 60 | `shell` | emulator | `run`, `eval`, `expand`, `script_run`, `vars`, `keywords`, `shell.alias` |
| 70 | `catalog` | emulator | what the emulator can build or fit: `models`, `families` (the models grouped by family, oldest first), `profile(model)`, `nubus_cards`, `pci_cards`, `vroms`, `proms` |
| 100 | `appletalk` | network | the simulated network |

Each root child carries its **domain** (`object_set_domain`: machine,
emulator or network), which draws the dividers at the tree's top.  The
scheduler (`machine.scheduler`: running the machine; its `mode` / `speed` /
`min_speed` / `max_speed` are the host's pacing, reached through the
machine) and the debugger (`machine.debug`: breakpoints, logpoints,
watchpoints, `find`, `mac`) are the machine's, so the root has neither, and
the host's keyboard and mouse are `machine.input`.

#### 2.1.5 Metadata: docs and types

A class declares a one-sentence `doc`; an object can override it
(`object_set_doc`), and `object_doc` answers the object's doc, else its
class's.  A method may declare a `result_doc` and `examples`.

`meta.members(values?)` describes each member with, besides name, kind,
category, label and doc: for an attribute
its `type` descriptor `{kind, width, presentation, enum}` (presentation is
the first of path / hex / bin, `VFLAG_PATH` marking a string
that names a VFS path); for a method its `args` (name, doc, type, optional,
rest, default), `result` type and, when declared, `result_doc` and
`examples`; for a child `collection` (and a container's live `indices` /
`keys`) and, at the root, `domain`.

`shell.lint_members()` (internal) walks the live tree (`object_walk`, the
one walk that hands out every object once with its canonical path) and
reports every documentation gap: per class, once, the members' own gaps
(`object_member_doc_gaps`, beside `object_validate_class`: an undocumented
basic-tier argument, an untyped argument without `OBJ_ARG_POLY`, a `VK_ANY`
result without `result_doc`) and an example with a path that does not
resolve (checked with `shell.highlight`); per node, a node shown in the
basic tier with no doc. What a declaration gets outright wrong (an enum
without its values) the class validator refuses. `tests/integration/member-docs`
fails on any gap not in its allow-list, which may only shrink (it is empty).

A doc says what a member is; the usage text says how to call it.  So an
argument's default is declared (`default_value`, which usage prints as
`(default …)`) rather than written into its doc; a default that is computed
is declared as `default_doc` (shown after the doc as `; omitted: …`); and
invocation forms go in `examples` (`EXAMPLES("…", "…")`). A string argument
that names a VFS path is `ARG_PATH(name, doc)`. `arg_has_default` (a value
other than none or the empty string), `member_is_readonly`,
`member_is_basic` and `member_is_listed` are the one reading of those
questions for meta, usage and lint.

`machine` is the instance; `catalog` is the catalogue. Expansion slots sit
under the node that decodes them: a board's `children()` emits each bus's
slots under it (`nubus_emit_slots`, `pci_emit_slots`) -- YANCC or Kiwi as
`machine.board.nubus_bridge` on the MCU and MEMC boards, BART on PDM, each
Bandit (`machine.board.pci_bridge[b]`) and Chaos on TNT, Grackle on Gossamer
-- and where the glue decodes slot space they are `machine.nubus`'s. NuBus
and PCI build their `slot` collection the same way
(`peripherals/card_slots.c`): one `slot[N]` node for **every slot the
machine declares** (a socket or a built-in slot), populated or not, carrying
`number` and `empty`. An empty slot is its node with `empty` true and no
`card` child; a populated one has `empty` false and its card under `card`,
whose class is its kind's (`mdc_8_24`, `mach64_gx`, ...). PCI's slot nodes add the declaration (`label`,
`firmware_name`, `bus`, `device`, `irq`). The root's own
methods are `find`, `objects`, `attributes`, `methods`, `help`, `time`,
`quit` and `echo`; `objects`, `attributes` and `methods` (each taking an
optional path) are command-line aliases of `<path>.meta.children`,
`.attributes` and `.methods`.

#### 2.1.6 Objects are instances; nodes are addresses

An `object` is a runtime instance of a class. It carries a back-pointer
to module-private state (a `cpu_t *`, a `scsi_t *`, …) that the class's
getters cast through `object_data(self)`. Object trees grow at attach
time and shrink at detach time; the `emu` root persists for the
lifetime of the process.

A `node_t` is the address of *something* in the tree: a triple of
`(object, member, index)`. The shell, the JSON bridge, scripts, and
held breakpoint references all carry the same shape. `node_get` reads;
`node_set` writes; `node_call` invokes a method. The resolver
(`object_resolve`) turns a dotted path string into a node in one walk.

When an object disappears (a machine teardown removes a peripheral, a
breakpoint is deleted), the framework fires per-object invalidator
hooks so listeners that hold cached `node_t` references can drop them.
This keeps held-state consumers (logpoint conditions, watch paths)
from dereferencing freed objects.

#### 2.1.7 Where a device is: the machine's tree, and `find`

A machine's devices sit where the hardware puts them: a chip under the chip
or board that hosts it (`machine.board.amic.via1` on a Power Macintosh 7100,
`machine.via1` on a IIci), a SCSI controller with its `bus` and the bus's
`device[n]` bays, NuBus and PCI slots under the bridge that decodes them
(`machine.board.nubus_bridge.slot[n]`, `machine.board.pci_bridge[b].slot[k]`)
or under `machine.nubus` where the glue decodes slot space.  A path therefore
depends on the model.  Code that serves every model does not spell one; it
asks what the object is for:

```
find role=floppy_drive                    every floppy drive, in tree order
find class=av_digitizer                   every object of that class
find role=scsi_device root=machine.board  only under that subtree
```

`find` (a root method; `find{role = "scsi_bus"}` in Lua) answers object
references in depth-first tree order.  A class may carry one **role** tag
(`class_desc_t.role`; read as `<node>.meta.roles`): `floppy_controller`,
`floppy_fdc`, `floppy_drive`, `scsi_controller`, `scsi_bus`, `scsi_device`,
`ata_controller`, `ata_device`, `disk`, `image`, `display`, `sound`,
`ethernet`, `serial`, `via`, `rtc`, `interrupt_router`, `adb`, `keyboard`,
`mouse`, `input_controller`, `nubus_slot`, `pci_slot`, `printer`, `appletalk`, `video_in`,
`audio_in` (grep `.role =` for the current set).  The web page finds its
floppy drives this way, and the test library's `M.role(r)`
(`tests/integration/lib/mac.lua`) is the first object with a role.  C code
does the same: `machine_find_role(role, n)` returns the data of the `n`th
object with that role in the same order (`machine_find_role_node` its
node), skipping internal nodes.

Every family builds the same core under `machine` before its own chips:
`memory`, `scheduler` and `cpu` (with its `mmu` where the CPU has one); the
boards built on `m68k_board_core_children` then add `interrupt_router`,
`rtc`, `serial`, `via1` / `via2`, `appletalk` and `printer`
(`machine_serial_children`).  Most families put the board's own decode and
chips under `machine.board`; the bays are wherever their bus is.

## 3. Behaviour

### 3.1 Path forms

Every consumer of the object tree uses the same four path shapes — the
shell, JS, expression interpolation, and integration scripts speak the
same language:

| Form | Meaning | Example |
|------|---------|---------|
| `path` | Read the attribute, format the result, return / print | `machine.cpu.pc` |
| `path = value` | Write the attribute (setter) | `machine.cpu.d0 = 0x1234` |
| `path arg arg …` | Call the method, shell form (whitespace-separated args) | `machine.floppy.drive[0].insert /tmp/fd0 false` |
| `path(arg, arg, …)` | Call the method, Lua form (scripts, Lua lines, `${…}`) | `machine.memory.peek.l(0x1000)` |

Shell form is what a terminal command line uses (argument mode, see
[lua.md](../lua/lua.md), "The terminal"). Lua form is what scripts, Lua
terminal lines, breakpoint conditions and the `${…}` slots of templates
and logpoint messages use. Both compile to the same `node_call` underneath.

In Lua the root children are globals and a path is a proxy: indexing it
down to an attribute is a `node_get`, assigning one a `node_set`, calling a
method a `node_call` ([lua.md](../lua/lua.md), "The tree from Lua").
`${…}` (in an `F"…"` template, a `"…"` command-line argument or a logpoint
message) evaluates a Lua expression and splices its formatted value. Lua's
bitwise operators `&`, `~` (xor) and `|` bind *tighter* than its
comparisons, where C binds them looser. So
`machine.cpu.sr & 0x2000 == 0x2000` means `(sr & 0x2000) == 0x2000` here
and `sr & (0x2000 == 0x2000)` in C. Truthiness is Lua's (only `nil` and
`false` are false), except in a breakpoint condition, where 0 and none are
false too and an error counts as true. An error from a node operation is
raised; `gs.try` / `pcall` catch it, so
`not gs.truthy(function() return machine.cpu.broken end)` is true when the
attribute is missing or false.

A value read from the tree is a Lua value (`VK_MAP` a table, `VK_LIST` a
**1-based** sequence), so the segments after it index it the way Lua does
— dotted `map.key`, bracket `map["key"]`, and numeric `list[N]` — after a
call form and through locals alike:

    machine.rom.identify("boot.rom").compatible[1]   -- call → map → list → value
    catalog.profile("se30").capabilities.mmu.kind
    local info = machine.rom.identify("boot.rom")
    print(info.checksum, info["name"])
    for k in pairs(catalog.profile("se30").capabilities) do print(k) end   -- keys

`pairs` over a map iterates its entries in the tree's order; `#list`
counts a list's items. Maps are values: changing the table does not write
the tree — there is no `map.key = …` write path.

`$name` reads an alias in a terminal line, a breakpoint condition or a
template (a script names the path, or holds a proxy in a local). The alias
table's entries behave as **reference bindings** — they store path text and
re-resolve on every access, so they survive `machine.boot`:

- **Built-in aliases** are registered by subsystems at `*_init` time.
  `cpu_init` sets up `$pc` → `machine.cpu.pc`, `$d0` → `machine.cpu.d0`, … . Re-
  registering with the same target is a no-op, so repeated machine
  boots are safe.
- **User aliases** are added with `shell.alias.add`
  (`shell.alias.add NAME PATH` at the terminal). They cannot collide with built-ins or
  reserved words, and they don't persist across the process.

#### 3.1.1 Reserved words

The reserved words are Lua's (`local`, `function`, `if`, `then`,
`elseif`, `else`, `end`, `while`, `do`, `for`, `in`, `repeat`, `until`,
`break`, `goto`, `return`, `and`, `or`, `not`, `true`, `false`, `nil`),
plus `none`, a command line's literal for no value.  These may not be
used as member, alias, or command names (`object_validate_name`), since a
script could not spell Lua's as `a.b`.
One table in `parse.c` holds them all, with each word's syntax;
`shell.keywords` and completion read it. `on`/`off`/`yes`/`no`
are **not** reserved — they remain accepted as input coercions for
bool-typed argument slots only.

#### 3.1.2 Library conventions

- **Methods return data; surfaces do the printing.** Search results
  come back as lists (`machine.debug.find.str(...)` → list of addresses; empty =
  not found; in Lua the list is a 1-based sequence, so `[1]` is the first hit). `*.list` printers are retired:
  an indexed collection read without an index (`machine.debug.breakpoints.entries`)
  returns the entry objects as a list, and the REPL renders a list of
  same-class objects as a table -- and a list of maps with the same keys
  (`files.list`) as a table of those keys (`shell.c`).
- **Success/failure flows as value-or-`VK_ERROR`**, never a printed
  message plus a bool. `VK_BOOL` returns are reserved for methods whose
  *answer* is a boolean (`files.path_exists`).
- **Absence is never `none`.** "Not found" is an empty collection;
  failure is `VK_ERROR`; `none` is the no-value (`nil` in Lua,
  `gs.none` inside a list).
- **Named arguments replace spec strings.** `machine.debug.logpoints.add
  addr=0x16A width=l mode=write level=5 message="…"` — no flag
  grammars inside strings.
- **Deferred evaluation is a parameter type.** `OBJ_ARG_TEMPLATE`
  slots store the raw string body; the subsystem evaluates it at fire
  time with per-fire bindings (`$value`/`$addr`/`$size` for logpoint
  messages).
- **Tree layout:** emulated hardware lives under `machine.*`, and so do
  the machine's own run and debug surfaces (`machine.scheduler`,
  `machine.debug`, `machine.input`, `machine.screen`); the emulator's
  tooling and session surfaces (`checkpoint`, `recorder`, `files`, `log`,
  `shell`, `catalog`) live at the root.

### 3.2 Typed dispatch validation

`node_call` and `node_set` enforce each method's `arg_decl_t[]` and
each attribute's slot declaration before invoking the body. Bodies
do not re-check kinds, arity, widths, non-emptiness, or enum
membership; the framework rejects mismatches with a uniform
`VK_ERROR` and the body never runs.

The same engine drives both surfaces — methods are N-tuples of
typed slots, attributes are 1-tuples — so the validation vocabulary
and error wording are identical regardless of where the input
arrived from.

#### 3.2.1 What the framework checks

- **Arity.** Required parameters must be present; `OBJ_ARG_OPTIONAL`
  parameters may be omitted; `OBJ_ARG_REST` (last slot only) slurps
  any remaining items into the body's argv. Calls with too many
  arguments are rejected unless the last slot is rest; even then a call
  is capped at `OBJ_VALIDATE_MAX_ARGS` (16, object.h) arguments in all,
  the size of the scratch buffer the validator works in.
- **Kind match.** `argv[i].kind` must equal the slot's declared
  kind (with the coercion exceptions below).
- **Width fit.** `VK_INT` / `VK_UINT` slots that declare `width=1/2/4/8`
  reject values whose bit pattern doesn't fit. Width `0` (or `10`,
  used by FPU extended-precision attributes) means "no explicit
  bound". Catches the silent truncation problem that used to hide
  in `machine.cpu.pc = 0x100000000` style writes.
- **Paths.** A relative path in an argument marked `VFLAG_PATH` is made
  absolute against the current directory once `files.cd` has moved it, so
  every method that takes a path follows `cd`; `OBJ_ARG_OWN_PATH` leaves it to
  the method (`recorder.start`'s default folder, `log.set file=off`).
- **Non-empty strings.** Slots flagged `OBJ_ARG_NONEMPTY` require a
  non-NULL, non-empty `VK_STRING`.
- **`none` as "unset".** A slot flagged `OBJ_ARG_NONE_OK` also takes
  `none`, which the setter reads as "clear it", and its getter may answer
  `none` while unset; every other kind still has to match. It is for an
  attribute that is either a value or nothing, such as
  `machine.serial.a.output` (a file path, or `none` when no output is
  attached).
- **Enum membership.** `VK_ENUM` slots validate the index is in
  `enum_values`; `VK_STRING` input is looked up against the same
  table and rewritten to `VK_ENUM` so the body always sees the
  enum form (see coercion below).
- **`VK_OBJECT` non-NULL.** `VK_OBJECT` slots reject `argv[i].obj == NULL`.
- **Default fill.** Optional parameters that declare a `default_value`
  are synthesised into the rewritten argv when the caller omits them,
  so the body reads `argv[N]` without an `argc` check. An optional
  parameter with no default that the caller skips — at the tail, or as a
  hole before a later named argument — reaches the body as `none`
  (`VK_NONE`); every declared slot is readable, and `argc` counts through
  the last slot that was given or defaulted. A slot flagged
  `OBJ_ARG_GROUPED` belongs to an all-or-nothing group the body checks by
  count, and may not be skipped alone.

#### 3.2.2 Coercion policy

Cross-kind input is accepted in a small, deliberate set of cases.
The body always sees a value matching the declared slot kind:

- **`VK_INT` ↔ `VK_UINT`.** Width fit is checked under the input's
  signedness -- except that a non-negative `VK_INT` (a script's
  integer) into a `VK_UINT` slot may use the slot's whole unsigned
  range -- then the bit pattern is reinterpreted under the declared
  signedness. So `machine.cpu.pc = -1` succeeds and stores
  `0xFFFFFFFF`, `machine.cpu.sr = 0x8000` fits `width=2`, and
  `machine.cpu.d0 = 0xDEADBEEFCAFE` against `width=4` is rejected.
  The 68K register attributes all declare their width (4, `sr` 2,
  `ccr` 1), so a value too wide is refused, never truncated.
- **`VK_INT` / `VK_UINT` → `VK_FLOAT`.** Numeric input widens to
  double. The reverse (`VK_FLOAT` to integer slot) is rejected;
  callers needing truncation must cast in the expression.
- **`VK_INT` / `VK_UINT` 0 / 1 → `VK_BOOL`.** Other integers (`2`,
  `-1`, …) are rejected. A string coerces through the one boolean
  vocabulary (`val_parse_bool`: `true/false/on/off/yes/no/1/0`).
- **`VK_STRING` → `VK_ENUM`.** A string is matched against the slot's
  `enum_values[]` table and the body receives a `VK_ENUM`. Wrong
  names produce a `must be one of {...}` error.
- **`OBJ_ARG_STRICT_KIND` opt-out.** A slot with this flag accepts
  exactly its declared kind and disables the coercions above.

#### 3.2.3 `VK_ANY` slots

A slot declared with `kind = VK_ANY` is the explicit "accept any
kind" sentinel — the framework skips kind / width / enum checks
and the body discriminates the input. Used for legitimately
multi-kind attributes and parameters: `machine.rtc.time` accepts either an
ISO-8601 string or a Mac-epoch integer; `machine.input.keyboard.press` accepts
either a key name or an ADB keycode (and an integer means the same key on
every machine — the Lisa's own wire bytes live on `keyboard.raw`); `machine.memory.dump.addr` accepts
either an address integer or an alias / expression string. Most
slots should declare a concrete kind; the sentinel is reserved for
genuine dual-input shapes.

An *argument* slot spells it `VK_ANY` only: `object_validate_class`
refuses `VK_NONE` there, which every client (`meta.members`, `help`)
would read as "takes nothing". An attribute has no `VK_ANY` type, so a
multi-kind attribute (`machine.rtc.time`) is typed `VK_NONE`, which
`meta.members` reports as `any`. On a method's *result* slot the two
differ: `VK_NONE` means "returns nothing" and `VK_ANY` means
"polymorphic" — see below.

`VK_ANY` is a declaration-only constant, deliberately outside
`value_kind_t`'s enumerated range: it describes what a slot accepts
or promises, never what a live value is, so switches over a value's
kind stay exhaustive without a dead arm.

#### 3.2.4 Argv rewriting and ownership

Validation copies the caller's argv into a stack-scratch buffer
when any coercion fires or any default needs filling. The caller's
argv is never mutated and the body must not call `value_free` on
items in argv (the existing convention). When the caller passes a
heap-owning value (e.g. `VK_STRING`) to `node_set` and the validator
coerces it to a different kind (e.g. `VK_ENUM`), `node_set` frees
the orphaned heap memory before calling the setter.

#### 3.2.5 Class-registration invariants

`object_validate_class` checks a class's declaration.  In builds without
`GS_FAST` (the debug and default headless builds) it runs at the first
`object_new` of each class, and a violation prints one line on stderr
(`object: class '<name>' invalid: …`) and the object is made anyway;
the release builds (`GS_FAST`: the shipped wasm build and `MODE=fast`) do
not check at all.  The rules:

- Required parameter follows an optional one.
- More than one `OBJ_ARG_REST` slot, or `OBJ_ARG_REST` not on the
  last slot, or `OBJ_ARG_REST` combined with `OBJ_ARG_OPTIONAL`.
- `default_value` set on a non-optional parameter, or whose kind
  doesn't match the slot; `default_value` and `default_doc` together.
- `VK_ENUM` slot with no `enum_values` table.
- Arg-only flags (`OBJ_ARG_OPTIONAL`, `OBJ_ARG_REST`,
  `default_value`) set on an attribute slot.
- Member `flags` outside the visibility category bits.
- A method with `nargs != 0` but no `args[]` table. A method without a
  table skips validation altogether, so it may not claim an arity; a
  variadic method declares an `OBJ_ARG_REST` slot instead (root `echo`
  takes a `VK_ANY` rest).
- More than one collection member in a class, or a collection that hands
  out no entries (`by_index.get` or `by_key.lookup`), or a `next` /
  `next_key` without its `get` / `lookup`.

This turns class-author mistakes into first-boot failures rather
than first-call surprises.

#### 3.2.6 Return-kind assertions (debug builds)

In debug builds the framework asserts that getter returns, method
results, and setter returns match their declarations, through the
project's `GS_ASSERTF` handler. A getter for
a `VK_UINT, width=4` attribute that returns `VK_STRING` fails the
assertion immediately; a method declared `result = VK_NONE` that returns a
non-error value also aborts. `VK_ERROR` is always allowed (in-band
error). Release builds compile the asserts out, so the production
cost is zero. Integration and unit tests run with assertions
enabled so cross-kind regressions surface in CI rather than only
locally.

A method whose result kind genuinely depends on its arguments
declares `result = VK_ANY` and is not checked. Two methods do today:
`machine.debug.mac.globals.read`, which hands back a `VK_UINT` for a
1/2/4-byte low-memory global and `VK_BYTES` for a wider one
(`KeyMap`, `EventQueue`, `FileVars`, …), and `recorder.extract`
(`true` for a frame, a count of sample frames for sound). Declaring that method
`VK_UINT` aborted the process on every wide global (issue #106);
`VK_NONE` would have aborted on all of them, since a `VK_NONE` result
slot asserts that the method returns nothing at all. Reach for
`VK_ANY` only when the polymorphism is real — a concrete kind is
still the norm, and it is what makes the assertion useful.

### 3.3 Lifecycle

Objects in the tree fall into two camps:

- **Process-singletons.** Stateless or process-global facades — the
  archive extractor, `files`, `log`, `shell`, `catalog`, `pacing`, the
  `machine` container and the `checkpoint` orchestrator —
  attach themselves at `core_init` time via their owning module's
  `*_init` (or `*_class_register`) function and stay attached for the
  process lifetime. Their methods consult the active machine where
  needed but do not hold per-machine state on the object node itself.
- **Machine objects.** Everything under `machine` — the CPU, memory,
  scheduler, board, chips, buses, bays, cards — is built when a machine is
  created (`system_create` → the build engine, below) and destroyed with
  it. A few nodes are made by their owner rather than emitted (a bay's
  `image` node, the indexed containers such as `scsi[n]`, `machine.input`,
  `machine.screen`, the debugger); they are torn down with the machine too.

The root is created once, with its class (the top-level methods), by
`root_init` at `core_init` time, which also attaches the shell namespace.
Everything a machine brings is in its own tree under `machine`, built and
destroyed by the build engine; there are no per-machine install hooks.

**One machine at a time.** `machine.boot` and `checkpoint.load` both
validate, then destroy, then build: once everything that can be checked
without a machine has been, `system_replace_begin` destroys the running
machine (its tree goes with it), and `system_create(new)` builds the new one
in place, as the running machine: there is no second machine, so nothing
is built beside one, and the accessors that name the running machine
(`system_scheduler`, `system_memory`, ...) name the one being built.
`system_install(new)` then announces it (the label, the AppleTalk cable,
`machine_booted`).  A request that fails validation leaves the running
machine's tree, label and state untouched; a build that fails after the
destroy leaves no machine (`machine_shut_down`).

The result is that paths like `machine.cpu.pc` resolve as soon as a machine is
booted and disappear cleanly when the machine is torn down, without
the caller having to track machine-lifetime explicitly.

### 3.4 Building a machine

A machine is built one object at a time by the build engine
(`src/machines/runtime/machine_build.h`), from its classes:

    build(parent, name, class, params):
        obj = new object of class, under parent
        class.children(params, emit)    -- recurse: build each child
        class.construct(obj)            -- its own state
        class.connect(obj)              -- its descendants' wiring

A class says how its objects are built in `class_desc_t.build`
(`object_build_ops_t`) and how big its parameter struct is
(`params_size`); the engine keeps a copy of each object's parameters
(`object_params`).  A class with no `build` (a view, a namespace, an object
its owner makes) is not built by the engine.

#### 3.4.1 Parameters and the description

What an object is built as -- its **construction parameters** -- is its
entry in the machine's **description** (`machine_desc_t`,
`src/core/description.h`): a tree of (name, class, parameters) nested as
the objects are, an entry found by the object's canonical path, its
parameters a map of plain values.  The description is the one
authoritative copy: a resolver produces it (from a boot document,
`machine_config_resolve`, or from a checkpoint, `read_description`), the
build reads it, a run-time attach or eject edits it, a checkpoint writes it
([checkpointing.md](../checkpointing.md#32-the-description)).

- **The root's parameters** are the machine's: the model, RAM, the ROM by
  content id, the floppy count, the options, the startup device, the
  built-in video port's strap, the slot table, the ejected media
  (`machine_params.h`).  A family reads them through
  `machine_build_params_t` (the description, and the typed reads every
  family makes).  Where a parent cannot know a child's shape (a slot's
  card) the child's parameters are carried in the parent's as a nested
  value and passed through by `children()`.
- **A described child** is one whose class and parameters only the
  description knows: a bay's medium, the entry `<bay>.image`.  The engine
  builds it from its entry once the bays exist, after the rest of the tree,
  and the dry run lists it as the build makes it (`machine_describe` takes
  the description).
- **Parameters are attributes.**  An object's parameters read back as
  read-only attributes of the object -- `machine.ram_kb`,
  `machine.floppies`, `<bay>.image.source` -- where its class has no member
  or child of that name (the path resolver's last resort,
  `object_set_params_provider`), and all of them, shadowed or not, as
  `<object>.meta.params`.  `machine.config` is the whole description.
- **Field tables.**  A class whose parameters are a plain C struct
  describes them once (`param_field_t`, `PARAM_FIELD`), and
  `params_put` writes the struct into its entry and `params_match` compares them:
  a slot's seat (`slot_opts_t`), a bay (`machine_storage_dev_t`), the
  startup device, and every built object's parameters through its build
  operations' table (`object_build_ops_t.fields`).
- **Once built**, every object the build made is an entry with its class
  and its parameters (`machine_build_describe`), so the description shows
  the tree a restore of it will build; the restore's dry run checks each
  entry against the parameters `children()` gives it (`params_match`).

- `children(params, emit)` is **pure**: it names the objects an object has
  for its parameters, in build order -- `object_emit_child`,
  `object_emit_entry` for an entry of an indexed collection (`scsi[0]`,
  `pci_bridge[1]`), `object_emit_with` / `object_emit_entry_with` for an
  object of a class several devices share, built by the device's own
  operations, and the `_at` forms for one that ends up under another node,
  a `place` such as `board.amic` or `board.pci_bridge[0].gc`.  A placed
  object is built at its place when that node exists already -- the family
  emits it first -- else under its emitter, for the family to move
  (`machine_node_move`); either way its emitter finds it by name.
  `children` allocates nothing that outlives the call, reads no global and
  does no I/O.  It is the only way the engine's objects come to exist.
- `construct(self, params, cfg)` makes the object's state once its children
  exist and returns it (NULL fails the build; `machine_build_fail` says
  why).  It calls no other device; the machine's infrastructure (memory map,
  scheduler, CPU) is reached through `cfg` (`machine_build_config()`).  A
  device's constructor claims the node the engine made: the construct
  passes its `self` down to the device's init function, which hands it to
  `object_claim(node, …)` (nothing global says which node a running
  construct may take), and a caller that builds the device alone passes
  NULL and gets a new node, so the same constructor serves both.  A
  construct may instead give the node other data (`object_set_data`), for a
  block that spans the board.  What it returns is recorded before the
  object's `connect` runs, and a parent reaches its children's state with
  `machine_built_child` / `machine_built_state` / `machine_built_node`.
- `connect(self, cfg)` joins the lines and ports among the object's
  descendants whose lowest common ancestor it is: the only place
  connections are made.  The shared recipes for common pairs (an RTC, an
  ADB transceiver, a Cuda or an Egret on VIA1) are in
  `src/machines/runtime/chip_classes.h`.
- `destroy(state, cfg)` frees what construct made and cancels the object's
  own events.  A device's delete also frees the node it claimed; the engine
  deletes every other node.
- `made(params, emit)` (optional, pure like `children`) names the objects
  a construct makes itself -- a SCSI bus and its `device[n]` bays, a
  floppy controller's `drive[n]`, an ADB bus node -- so a dry run
  (`machine_describe`) lists every object of the machine, the set a
  checkpoint's index must equal.  The engine builds none of them.
- **At run time** the same engine builds and destroys a child
  (`machine_build_child`, `machine_destroy_child`): a bay's medium at an
  insert and an eject, the one kind of object that comes and goes while a
  machine runs.  The description entry is made first and the child built
  from it, so `children()`'s rule -- an object exists because the
  description says so -- holds while the machine runs.
- `life` (optional) is the lifecycle of an object whose class several
  devices share and so does not carry one: called with what the construct
  returned.

The order is one pass: an object's node is made, then its children are
built (each with its own construct and connect), then its own construct,
then its connect, once its whole subtree exists.  So no child's construct
may reach its parent's state or a sibling; a sibling's wiring is their
common ancestor's `connect`.  The engine records the objects in the order
their nodes are made (a parent before its children).  The families emit the
infrastructure first (`memory`, `scheduler`, `cpu`), so it exists for every
later construct.  The scheduler comes before the CPU: the CPU's construct
attaches the core to it (`scheduler_attach_cpu`) and registers the core's
own event types there (the PowerPC decrementer, `ppc_bind_time`).

**The root step.**  The `machine` node exists already.  A build runs the
family's operations (`hw_profile_t.family`) on it with the machine's
description as parameters (`machine_build_params_t`: the profile, the
description, and the typed reads of its root entry), exactly as for any
other object, except that a family root
keeps no state: it has children and a connect, no construct and no
destroy.  A family emits the objects every board of its kind has
(`m68k_board_core_children`, `ppc_core_children`, `quadra040_children`) and
its own chips; its board object keeps typed pointers to them (`m68k_core_t`,
`ppc_core_t` and the family's own), and the root's connect first does the
board's decode (memory claims, the I/O island tables), then the wiring.
Once the engine reaches that step every object below the root is built and
connected; among the wiring is each slot's interrupt line, which a card
drives and the board or bridge that aggregates the slots receives
(`card_slots_connect_irq`).  `config_t` holds the machine's infrastructure
(memory map, CPU, scheduler, the 68k board's interrupt router) and its
description (bays and ejected media included), and no device: core code finds
a device by its role (`machine_find_role`, [above](#217-where-a-device-is-the-machines-tree-and-find)).

**Teardown** (`machine_teardown_bracket` in `system.c`): the scheduler
stops, the debugger goes, then `machine_build_destroy` runs every built
object's `destroy` in the reverse of the order they were made -- children
before their parent, the infrastructure last -- and deletes the remaining
nodes.  What an object holds beside the engine (the V8 video's buffers, the
IIfx FMC's inverted ROM image) is its own destroy's to free.

Because `children` is pure, running it without building
(`machine_describe`) lists exactly the objects a build makes, with their
paths, classes, parameters and lifecycles.  Two things use that list:

- **Validation before destroy.**  `checkpoint.load` checks, before it
  touches the running machine, that the checkpoint has a block for every
  listed object that has one and none outside them, that each is one its
  class can read (`object_life_t.check`, a pure check of the block against
  the object's parameters, which may emit facts about it), and that every
  invariant across blocks its classes list holds over those facts:
  `machine_validate`.
- **The consistency pass.**  A debug build checks after every build that
  the list is exactly what was built -- the same objects, in the same
  order, of the classes emitted, at the paths named -- so a `children` that
  is not pure, or a family that moves an object somewhere other than it
  declared, fails at once.

#### 3.4.2 What an object does over its life

`class_desc_t.life` (`object_life_t`) holds what a machine's objects do once
built; each operation takes the object's data, and a class leaves out what
it does not have:

| Operation | When it runs |
|---|---|
| `power_on(self)` | A new machine: once the whole machine is built and connected, over every built object in construction order (`machine_build`), never on a restore.  A power cycle (`machine.restart`): over the tree (`object_power_on_tree`).  It sets the object's volatile state -- what a power-up initialises and /RESET does not reach included (the Lisa MMU's START latch, the ASC's Power On Clear, Cuda's host handshake) --, writes only its own state and drives no line, so the order does not matter. |
| `reset(self)` | The board's /RESET net: `object_reset_tree` over the machine's tree (`system_reset_devices`), in attach order (the build's, as `object_power_on_tree`; never the SYSTEM tab's display order).  Each object on the net resets itself; a board object resets the decode state it holds (the ROM overlay) and the chips whose reset it fans out, a card its bus's RST#. |
| `save(self, cp)` / `load(self, cp)` | The object's checkpoint block, keyed by its path: saved by a walk of the tree, loaded over the object as built once the whole machine exists ([checkpointing.md](../checkpointing.md)). |
| `check(params, cp, path, facts)` | Pure: whether a saved block is one `load` can read, before anything is built.  It may emit named facts about the block (`check_fact_set`), keyed by an object's path. |
| `invariants` | Conditions across blocks, each a pure function over every fact the checks of a restore emitted (a 53C8xx's pending start and the scheduler's queue): run once per restore, after the checks; a file that violates one is refused ([checkpointing.md](../checkpointing.md#332-check-the-block-before-anything-is-built)). |

Every walk calls an object's build operations' life where they carry one
(`object_build_ops_t.life`, a class several devices share, called with what
its construct made), else its class's, called with its data
(`machine_object_life`): the build's power-on, a power cycle's and a reset's
walks over the tree, and the save and load of blocks.

A class may also carry the operations core asks of an object in its role
(`class_desc_t.role_ops`), found by the role (`machine_find_role_node`):
a display controller's raster (`display_role_ops_t`: what `system_display`
shows when no card has the monitor), a floppy controller's drives
(`floppy_role_ops_t`: insert and present), a keyboard-and-mouse controller
that takes the host's input itself (`host_input_ops_t`, role
`input_controller`: the Lisa's COPS; on a Macintosh the keyboard and mouse
are reached by their own roles).  The machine's frame tick is a connection:
the scheduler fires its `frame` pulse (`scheduler_frame`) once per VBL
frame-unit, and the family's connect wires it to the board, which turns it
into the 60.15 Hz interrupt and its cards' VBLs.

The CPU's `power_on` fetches nothing: it sets the saved `reset_pending`
flag, and the reset -- the CPU half of a reset, the 68k's vector fetch from
`$0`/`$4` included -- is taken when the CPU next runs (`cpu_run_sprint`,
`ppc_if_run_sprint`), against the machine as power-on and the board's
/RESET net left it.  So no `power_on` depends on another's (the vectors are
ROM only once the overlay is armed), and a checkpoint taken before the first
instruction resumes the same way.

Non-volatile state is set by `construct` from the parameters, a load then
replacing it: the parameter-memory records the configuration implies
(`config_seed.h`) are the RTC's construction parameter
(`rtc_params_t.seed`, computed by `mac_pram_seed` in the family's
`children`), and an Open Firmware NVRAM's or the Lisa's are written by the
construct of the chip that holds the store.

### 3.5 Machine lifecycle

Four operations put a machine in place or restart the one that is running.
Two are reset **levels** of the running machine; the other two build a new
machine, from a boot document or from a checkpoint. They differ in exactly
one thing: whether the machine is torn down. Only building a new machine
tears down; a reset or a power cycle keeps every device, so the
non-volatile stores, the mounted media, the Caps Lock latch and the
LaserWriter survive for the hardware's own reason -- nothing destroyed
them. A new machine inherits nothing from the old one. A fifth,
`machine.shutdown`, only tears down: the machine is destroyed and nothing
takes its place, so the core is as it was before the first boot.

| Level | Operation | What it does | Entry point |
|---|---|---|---|
| 2 | `machine.reset` | **Warm reset** (the reset button): the board's /RESET net, then the CPU back to its reset vector. RAM is kept. | `machine_method_reset` → `system_machine_reset` (`src/core/system.c`) |
| 3 | `machine.restart` | **Power cycle**: every object's `power_on` over the tree (`object_power_on_tree`: RAM cleared to the state a new machine's has, the ADB devices back at their defaults, the CPU's reset left pending, a board's power-on-only state, ...) and each expansion card's (`card_slots_power_cycle`) back to their constructed values -- video VRAM included, so the old picture does not outlive the power -- then the board's /RESET net; the CPU takes its reset when it next runs. Nothing is torn down or rebuilt. | `machine_method_restart` → `system_machine_power_cycle` |
| -- | `machine.boot(...)` | **New machine from a document** ([Boot arguments](#36-boot-arguments)): validates the whole document and its ROM, destroys the old machine, builds the new one and installs it. | `machine_method_boot` → `machine_boot_apply` (`src/machines/machine.c`) |
| -- | `checkpoint.load(path)` | Builds a new machine from a checkpoint: validates the file, its description, its ROM, the framing of every part, every image it names and a block for every object the description builds, then destroys the old machine and builds the saved one. | `system_checkpoint_load` (`src/core/system.c`) |
| -- | `machine.shutdown` | **Shut down**: stops the machine and destroys it with nothing in its place; no machine is left (`machine.created` false) until the next boot or load. Emits `machine_shut_down`. | `machine_method_shutdown` → `system_shut_down` (`src/core/system.c`; `tests/integration/machine-shutdown`) |

Level 1 is the 68k `RESET` instruction: the /RESET net alone, with the CPU
untouched (`system_reset_devices`). It has no verb -- it is an instruction
and a wire, not something a user does.

A machine can also switch itself **off**: the guest's Shut Down on a
soft-power model (the board's power-off pin, the Egret's or Cuda's PwrDown,
the IIfx's OSS, the Lisa's COPS) calls `system_power_off`
(`src/core/system.c`). The CPU stops executing (a 68K CPU is held as by
`cpu_power_off`), the run in progress ends, `machine.powered_off` reads
true and a `power` state event (`off`) goes out; nothing is torn down. The
level-3 power cycle (`machine.restart`, the web UI's Power on) switches it
on again and emits `power` `on`. The flag is not checkpointed: a restored
machine is on.

`machine.boot` and headless startup both go through
`machine_boot_apply`, so they share one sequence: validate, destroy, build,
install. Every check runs before the running machine is touched, so a
rejected boot leaves it untouched
(`tests/integration/boot-config`). `tests/integration/reset-levels` runs
the level contract over every model in the registry.

#### 3.5.1 What each operation keeps

| State | `machine.boot` | `machine.restart` | `machine.reset` | `checkpoint.load` |
|---|---|---|---|---|
| Devices | New | **Kept** | **Kept** | New |
| Model, RAM size, cards | From the document; each omitted field takes the model's default | Unchanged | Unchanged | From the checkpoint's description: the model, RAM size, each slot's seat and each card's ROM (its bytes in the checkpoint's files); a card's state is the block of its node |
| ROM bytes | Read from the `rom=` file before the running machine is touched, and built into the new machine's ROM region at construction | Unchanged | Unchanged | From the checkpoint, by content or file reference |
| RAM contents | Cleared to zero by the memory's `power_on` (built uncleared) | **Cleared** to zero | **Kept** | Read into place (built uncleared, not cleared first) |
| CPU registers | Reset | Reset vector, reset-state SR/VBR/CACR, MMU and TTx enables off | The same | Restored |
| PRAM (RTC parameter RAM) | Family construction defaults (`rtc_init` → `pram_defaults_apply`; tables in `src/machines/runtime/pram_defaults.h`) | **Kept** | **Kept** | Restored |
| NVRAM (`machine.nvram`: Grand Central on TNT/ANS, Heathrow on the beige G3) | Blank | **Kept** | **Kept** | From the checkpoint |
| RTC time | Host wall clock (local time) at construction; the Lisa's COPS clock starts at 1 January 1984 (`src/machines/lisa/cops.c`; hardware reference: [cops.md](../../../reference/machines/lisa/cops.md)) | **Keeps counting** | **Keeps counting** | The saved value |
| Mounted media | None. The old machine's images are closed (`system_destroy`); a CD bay is registered empty | **Kept** | **Kept** (`floppy_reset` keeps media) | From the checkpoint |
| Caps Lock latch | Released | **Kept** | Kept (`adb_reset` preserves held keys) | From the checkpoint's ADB state |
| ADB devices | New | Back at their default addresses (the bus loses power: `adb_power_on`) | Kept; the ROM's ADB SendReset resets them | Restored |
| Host pacing (`pacing.mode`, `.speed`, `.min_speed`, `.max_speed`; also reached as `machine.scheduler.*` while a machine runs) | Host state (the platform's run loop): untouched, and the new machine runs under it | Unchanged | Unchanged | Untouched: never in a checkpoint |
| vROM/PROM offer registries | Process-global; survive | Survive | Survive | Survive |
| A slot's ROM file (`vrom=`/`prom=`, a slot's `rom=`) | The document's, an argument of that slot's card; never written to the offer registries | Unchanged | Unchanged | From the checkpoint's description, which names the card's ROM by content; its bytes are in the checkpoint's files, so a checkpoint restores without the file |
| Each display device's monitor (the document's displays; `monitor=`, `video_sense=`) | The document's, an argument of the device: the built-in port's sense code, each card's monitor row and sense code in its slot entry | Unchanged | Unchanged | From the checkpoint's description: the built-in port's sense and monitor, each slot's seat |
| Each NuBus card's declaration ROM: Apple's or its substitute | Decided as the bus seats the card | Unchanged | Unchanged | From the checkpoint's description and files (Apple's bytes, or nothing for the substitute, which is regenerated) |
| Object tree | Machine-scoped nodes rebuilt (the build engine); process singletons (the `machine` container, `checkpoint`, `pacing`, `catalog`, `appletalk`, …) stay | Untouched | Untouched | Rebuilt |
| AppleTalk network (`appletalk.*`: the AFP server and its shares, the LaserWriter, the program-linking peer, their NBP names) | Host state: untouched, but for the LaserWriter, which restarts (a job in flight and what jobs made permanent go); the new machine plugs into it | Untouched | Untouched | As `machine.boot`: never in a checkpoint. Nor kept across a page reload: the web app saves none of it, and a reloaded page starts with only the default share |
| The machine's AppleTalk connection (`machine.appletalk`: link state and counters, ATP transactions, its ASP / AFP / ADSP / PPC sessions, forks, Apple events) | New, with no sessions; the old machine's sessions closed | Kept | Kept | Its block restored (enabled flag, link counters, session and ATP transaction numbering), with no sessions: the guest sees a restarted server |

**`machine.boot` inherits nothing from the running machine.** The
document is the whole specification. `model` and `rom` are required, and
every other field falls back to the **model's** defaults, never to the
previous machine. That holds across a model change too
(`tests/integration/boot-config`). For this reason the integration runner
passes the ROM explicitly: it starts headless with `rom=` and also exports
the same path as `--var ROM=…`, so a script re-boots with
`machine.boot{model = ..., rom = vars.ROM}`
(`scripts/run-integration-test.sh`). To get the machine you have again
from scratch, boot the same document again with `machine.boot`, or restore
a checkpoint with `checkpoint.load`; a bare `machine.boot()` is an error. A new boot does still see three kinds
of process-level state that are not part of any machine:

- scheduler pacing (the table above);
- the offer registries ([rom.md §3](../memory/rom.md#3-behaviour)),
  which a boot reads and never writes;
- the AppleTalk network (the table above), with the default share the
  platform published on it once, at startup (`system_set_default_share`).

There is no way to configure the next machine except its document: the
running machine's slot nodes describe what is installed, and a different
card is a different `machine.boot`.

**Device state is written to the device, never staged.** A caller who
wants a different clock, PRAM byte or NVRAM setting writes it on the
device, on the line after the boot: `machine.boot` leaves the guest at 0
instructions executed, so the write lands before the ROM has looked at
anything. There is no pre-boot form and no holder that survives into the
next machine.

**The /RESET net, and what a power cycle adds.** The net is the machine's
tree: `system_reset_devices` runs every object's `reset`, each object on
the net resetting itself and a board object the decode state it holds and
the chips whose reset it fans out. Levels 1 and 2 both run it, and level 2
adds only the CPU half (`cpu_reset_to_vector_*`, `ppc_reset`). A power
cycle runs every object's `power_on` first, which also covers what a
power-up clears and /RESET does not reach: the Lisa MMU's START latch and
descriptor RAM, the ASC's Power On Clear, the IIfx's OSS, IOPs and SCSI
DMA, Cuda's host handshake, the MEMC's video registers. Two shared pieces belong to every board: the ADB bus loses
power with the machine (`adb_power_on`), and with VIA1 reset the RTC's
`/CE` floats high, so the clock chip drops any half-done transfer
(`rtc_deselect`).

**Differences between families, and known gaps.**

- *The Lisa's warm reset.* A Lisa reset does not set the MMU's START
  latch -- only power-on does ([mmu.md](../../../reference/machines/lisa/mmu.md) §2.6) -- so
  `machine.reset` fetches the vectors through whatever map the OS left.
  What the hardware then does is the ROM's warm-start path and is not
  verified; `machine.restart` (power-on) is.
- *A failed build.* `machine.boot` and `checkpoint.load` check everything
  they can before the running machine is destroyed, and a request rejected
  there leaves it exactly as it was
  (`tests/integration/checkpoint-failed-restore`).  A build that fails
  after the destroy (the host out of memory, a file gone since the check)
  leaves no machine (`machine_shut_down`).
- Host-side state outside the construction configuration (volume,
  camera/microphone capture sources) is not part of a boot document. The frontend asserts it again (`app/web2/src/bus/boot.ts`,
  `reconcileUiWithMachine`). A restart keeps the machine, so the
  frontend re-asserts nothing after one.

### 3.6 Boot arguments

`machine.boot` takes only named arguments (`machine_boot_args`,
`src/machines/machine.c`). The shell writes them as `name=value`; the
JS bridge passes them as one JSON object (`initEmulator`,
`app/web2/src/bus/boot.ts`), whose `config` member is the configuration
document as a JSON string. An empty string, `0`, or `0xFF` for
`video_sense` means "not given". An explicitly empty value such as `rom=`
is rejected by the grammar before binding. On
success the call returns `true`; otherwise it returns a `VK_ERROR` and the
old machine keeps running.

| Argument | Kind | Default | Meaning and validation |
|---|---|---|---|
| `model` | string | **required** | Machine model id (`catalog.profile(id)` describes one). Rejected if missing or not registered (`machine_boot_apply`). |
| `rom` | string | **required** | Path to the ROM file. It must be readable and identify, by content id, as a known ROM that `model`'s profile names (`hw_profile_t.roms`), and be the model's ROM size ([rom.md §3](../memory/rom.md#3-behaviour); `boot_rom_read`). |
| `config` | string (JSON) | the model's default configuration | The configuration document ([below](#361-the-configuration-document)): options, floppy drives, storage devices, the startup device, expansion cards and the connected display. |
| `ram` | uint (KB) | the model's default memory | Sugar for `options.memory`. Must be one of the model's memory sizes (`catalog.profile(id).options`, the `memory` entry); a restored checkpoint's size passes the same check. |
| `rom2` | string | none | The second chip of a two-chip Lisa/XL ROM. The chips identify only after interleaving, so neither file is identified alone: the interleaved pair is identified and checked as one ROM (`rom_load_lisa_pair`, `boot_rom_read`). |
| `slots` | string | the slots' own cards | Per-slot configuration, `SLOT=CARD[,key=value]*;...` (`machine_slots.c`). `SLOT` is the slot number as the `slot[N]` nodes index it (decimal, or `$A` / `0xA`); `CARD` is a card id, `none` for an empty socket, or empty for the slot's own card. `mode=`, `custom=` and `rom=` set the slot's video mode, custom geometry and ROM file (`rom=substitute`: the card's substitute declaration ROM); any other key is a card option. Every entry is checked against its slot before teardown: the slot exists and takes a card, the card fits it, the mode belongs to the card (with the ROM it will run), the geometry fits it, the card accepts each option, and the ROM identifies as the card's. |
| `vrom` | string | resolved from the offers | A NuBus declaration-ROM file: the ROM of every slot whose card its content provides (sugar for those slots' `rom=`). The file must identify as a known declaration ROM (`vrom_identify_card`). |
| `video_card` | string | the slot default | Card id for the machine's **first** NuBus socket (on a machine with none, its built-in slot): sugar for that slot's `slots=` entry, which it may not contradict. Rejected on a model with no NuBus slots, and for an unknown id (with a "did you mean" hint). |
| `video_sense` | uint | the connected monitor's | A debug override of the **connected** display device's sense code; its monitor (and so its geometry) stays. 0–7 is the passive code; 8–14 is Apple's indexed numbering for monitors that answer the extended probe, which only a Quadra's DAFB built-in port takes. Rejected when the connected device is a PCI card (it takes its `monitor=` option). |
| `video_mode` | string | the card's default | Video-mode id for the first socket (sugar for its `mode=`). It must belong to that slot's card. |
| `custom_mode` | string | none | Custom resolution `WxHxD` for the first socket (sugar for its `custom=`), on the card's substitute ROM; only the 8•24 takes one (its kind's `custom_mode_fits` hook). Parsed and rejected with the reason. |
| `monitor` | string | the model's default | Sugar for `displays.builtin.monitor`: the monitor on the **built-in** video port, a monitor-catalogue id the port takes (`catalog.profile(id).displays.builtin.monitors`; the family's own legacy ids are accepted too). `none` leaves the port unconnected, which connects the monitor to the first display card instead. It resolves to the port's sense code at construction. |
| `pci_card` | string | the slot default | Card id for the machine's **first** PCI socket (sugar for its `slots=` entry). Rejected on a model with no PCI slots, and for an unknown id. |
| `prom` | string | resolved from the offers | A PCI expansion-ROM file: the ROM of every slot whose card its content provides. The file must identify as a known Open Firmware expansion ROM (`prom_identify_card`). |
| `pci_option` | string | none | `key=value[,key=value]` options for the `pci_card` socket (for example `vram=4m`; sugar for that slot's options). Each pair must be one the card advertises or its `accepts_option` hook accepts, or the boot is rejected. |

The sugar and `slots=` resolve, once, into one entry per configured slot
(`machine_slots_resolve`); below `machine_boot_apply` nothing knows the
sugar exists. A NuBus card runs Apple's declaration ROM when one is offered
(or its slot's `rom=` names one), else its substitute ROM, the emulator's
generated one ([nubus_generic_vrom.md](../peripherals/nubus_generic_vrom.md)).
A card the **document names** with neither -- a PCI card whose FCode
expansion ROM is not offered -- rejects the boot before teardown; a socket
that falls back to its *default* card degrades to an empty slot with a log
instead.

#### 3.6.1 The configuration document

`catalog.profile(id)` describes everything a model can be built with, as
one tree with every label written by the core
(`src/machines/machine_config.c`): `options` (memory, AppleTalk, the
Network Server's keyswitch and power supplies), `floppies` (each drive
position, named by its drive's canonical `path` -- `machine.floppy.drive[0]`,
`machine.board.grackle.heathrow.floppy.drive[0]` -- and the drive types it
takes, `none` where it may be empty), `storage` (each bus, named by its
canonical `path` -- `machine.scsi.bus`, `machine.scsi[1].bus`,
`machine.board.grackle.heathrow.ata.channel[0]`; the Lisa's ProFile port,
which has no bus object, by its one bay's, `machine.disk` -- with its units,
each with its `bay` path and position labels, its reserved IDs, the paths
of the buses it shares an ID space with, its bays, the device types it
takes and whether the startup record can name a device on it), `slots` and the
`cards` that fit them (with each card's ROM status, monitors, startup
modes and options), `displays` (built-in video and its monitors) and the
`monitors` catalogue (`src/core/peripherals/monitor_catalog.c`).
`catalog.default_config(id)` is the model's default configuration as a
document, which is also `catalog.profile(id).defaults`.

The document mirrors the tree, and names every drive by its bay's
canonical path -- there are no bus ids:

```json
{ "options":  { "memory": "8192", "appletalk": "active" },
  "floppies": { "machine.floppy.drive[0]": "hd", "machine.floppy.drive[1]": "none" },
  "storage":  [ { "bay": "machine.scsi.bus.device[0]", "type": "hd" },
                { "bay": "machine.scsi.bus.device[3]", "type": "cd" } ],
  "startup":  { "bay": "machine.scsi.bus.device[0]" },
  "cards":    [ { "slot": "nubus_c", "card": "mdc_8_24", "options": {} } ],
  "displays": { "builtin": { "monitor": "none" },
                "nubus_c": { "monitor": "13in_rgb", "mode": "640x480x8" } } }
```

On the Open Firmware Macs (`hw_profile_t.of_nvram_check`: the Power Mac
7500/8500/9500 and the G3s) the document may also carry `nvram`, Open
Firmware variables by name -- `{"nvram": {"use-nvramrc?": true,
"boot-command": "0 bootr", "nvramrc": "…"}}` -- each a string (booleans
may be JSON `true`/`false`), as `setenv` takes it.  It has no counterpart
in the tree and no default: absent, the board's factory store.

Each top-level key, when present, is the complete set for its node; an
absent key is the model's default, and within `options`, `floppies` and
`displays` an absent member takes its default (an absent display device
is unplugged when another one is connected).  `"storage": []` is a
machine with no drives; `"startup": null` is "no default startup device"
(the ROM searches).  A document that names a device by a bus id and a
unit (`{"bus": "scsi", "unit": 0, ...}`, the form before the bays had paths)
is refused as such: `storage[]: unknown member 'bus'`.  A CD-ROM drive on a
SCSI bus may name its drive
`model` -- `{"bay": "machine.scsi.bus.device[3]", "type": "cd", "model": "applecd600i"}`
-- one of the Apple drives `docs/internals/core/peripherals/scsi_cdrom.md`
§2.1.1.1 lists; absent, it is the profile's (`hw_profile_t.cdrom_drive`).
`startup` may also name a `partition`: the startup
volume's partition number on that disk as attached (`files.identify`'s `volumes`),
which a family whose firmware boots a partition seeds (the G3's Open
Firmware `boot-device`, for an ATA disk); the others ignore it.  A `model` member must agree with `model=`.  Images
are not configuration: they go after the boot into a bay.  Every device
the configuration declares is a bay object, whether or not a medium is in
it -- a floppy drive, a SCSI or ATA device, the Lisa's `machine.disk` --
found by role (`find role=floppy_drive`, `scsi_device`, `ata_device`,
`disk`) and named by its own path, with `label` (its name on its bus, "ID
0 · Internal hard disk bay"), `position` (with the bus's, "Internal SCSI ·
ID 0 · Internal hard disk bay"), `unit`, `type`, `present`, and a SCSI
CD-ROM drive's `model` and `model_name`; its `insert(path)` and `eject()`
change its medium, which is its `image` child.  This is what the web app's
Images panel offers an image to, and after a checkpoint restore it reads
`<bay>.image.source` to tell which image is in which bay.
`machine.attach_hd(path, n)` and `machine.attach_cdrom(path)` are shorthand
for the default configuration's Nth hard disk and its CD-ROM drive, and
answer the bay (an object reference); a bus's `attach_hd(path, id)` /
`attach_cdrom(path, id)` put a device at any ID, and add its bay to the
machine's description: the bay stays, empty, when the medium is ejected,
and a checkpoint rebuilds it.  A bay's `type` is `hd` or `cd` (a floppy
drive's is `floppy`), what the description says it takes.

The whole document is validated before anything is built, and a
rejection names the node at fault: an option value the model does not
offer (V1); a floppy drive type the position does not take (V2); a bus the
model does not have, a unit it does not have or reserves, a unit used
twice across buses sharing an ID space, a device type the bus does not
take (V3); a slot the model does not have, a card that does not fit it, a
slot used twice or excluded by another occupied slot (V4); a card option
value the card does not declare (V5); a card whose ROM is missing and that
has no substitute (V6); a display key that is not a display device of
this configuration, a monitor the device does not take, a mode the
monitor does not have, more than one connected monitor (V7); the legacy
card or display arguments beside the document's `cards` / `displays`
(V8); a startup device not in `storage`, or on a bus the machine's startup
record cannot name (V9; a model with no such record at all, the Plus,
ignores `startup`); an `nvram` on a model without Open Firmware NVRAM,
a variable the firmware does not have, a value it cannot take, or more
than its 2 KB partition holds -- each set on a factory store to find out
(V10).  `tests/integration/machine-config-validation` pins one case per
rule.

The document is a construction input only.  The parameter-memory records
that follow from it (`src/machines/runtime/config_seed.h`) are
construction parameters of the store that holds them -- AppleTalk's on/off
state in SysParam (with the rest of SysParam as the machine's own ROM
initialises it, `pram_defaults_t.sysparam`) and the default startup
device, then on the Open Firmware Macs the document's `nvram` variables
(`of_nvram_setenv_packed`) -- set by the store's construct; a restore's
load replaces them, and a reset or a power cycle never sees them, after
which the store is the guest's.

A running machine keeps no record of the document it was built from: each
fact is read from the object that holds it -- `machine.id`, `machine.ram`,
`machine.rom.path` / `.id`, each NuBus card's `id` and its
`declrom.path` / `.crc` (the declaration ROM the card resolved), each PCI
card's `id` (`find role=nubus_slot` / `role=pci_slot` lists the slots).  The
machine's description (`cfg->desc`, [above](#341-parameters-and-the-description))
is what it was built with and what it has become since -- every object's
parameters, the bays and their media, the ejected media: `machine.config`
shows it, a checkpoint writes it, and `checkpoint.load` builds from it before
each object loads its own block ([checkpointing.md](../checkpointing.md)).

**Headless command line.** The CLI arguments fill the same document and
call `machine_boot_apply` directly (`src/platform/headless/headless_main.c`):

| CLI | Boot document | Notes |
|---|---|---|
| `rom=<file>` | `rom` | Required. The CLI identifies the file itself first and exits if it does not identify (`rom_probe_file`). The directory's `*.vrom` and `*.prom` files are offered before the boot (`offer_sibling_card_roms`). |
| `model=<id>` | `model` | Defaults to the ROM's first compatible model, its rank-0 model (for the Universal ROM, `se30`). An id outside that list is refused with the list printed. |
| `ram=<kb>` | `ram` | Parsed with `strtoul`. A non-number becomes `0`, which means the model default. |
| `config=<file or JSON>` | `config` | A file holding the document, or the document itself. |
| `drive=<bay>:<type>[:<image>]` | `config.storage` | Repeatable: adds a drive, named by its bay's path as `catalog.profile` lists it (`drive=machine.scsi.bus.device[4]:hd:data.img`), to the default configuration's (or `config`'s), with its image attached after the boot. A CD-ROM drive's type may name its model, `cd@applecd600i`. |
| `fd1=<image>` (or a second `fd=`) | `config.floppies` | Puts a drive at the second position when the default configuration leaves it empty. |
| `video_card=<id>` | `video_card` | |
| `slots=<spec>` | `slots` | |
| `monitor=<id>` | `monitor` | |
| (none) | `video_sense` | Always `-1` (unset). |

`hd=` and `cdrom=` keep their meaning: `hd=` (repeatable) puts each image
in the model's next hard-disk bay, the boot bay first (the ProFile on a
Lisa), and `cdrom=` its image in the model's CD bay.  `vrom`, `prom`,
`pci_card`, `pci_option`, `video_mode`, `video_sense`, `custom_mode` and
`rom2` have no CLI form. A script that needs them calls `machine.boot`
itself.

### 3.7 Singleton lifetime

A class registered as a process singleton (`<module>_class_register()` from
`core_init`) stays registered for the life of the process. **There is no
unregister.** The absence of a shutdown path is deliberate: nothing in the
process lifetime needs one, and a half-built teardown story is worse than
none.

`object_root_reset()` is the test-only path that tears the tree down, and it
routes through `object_delete` so the invalidator contract still holds.

An embedding that builds and tears down the emulator repeatedly in one
process would need a whole shutdown path, not a piece of one.

## 4. Object-model / shell surface

### 4.1 Foundation for shell and configuration

The same tree is what users navigate interactively, what scripts
configure, and what the JS frontend operates on:

- **Interactive shell.** The terminal classifies the line — a command
  line or a Lua chunk ([lua.md](../lua/lua.md), "The terminal") — and
  dispatches to `node_get` / `node_set` / `node_call` based on the form. Tab
  completion walks the same tree; argument-position completion
  consults the resolved method's `arg_decl_t` table for enum values
  and other hints.
- **Scripts (headless).** Integration tests and reproducible boot
  scripts are Lua files over the same paths users type (root children
  are globals). `echo` is the Lua global (a root method of the same name
  is what `object_eval("echo", …)` reaches); `assert` is Lua's own
  and `F"…"` templates come from the `gs` library.
  Scripted machine setup (`machine.boot{model = ..., rom = ...}`,
  `machine.floppy.drive[0].insert(...)`, `machine.scsi.bus.attach_hd(...)`) is the same
  call sequence whether it runs from a script, from the user's
  terminal, or from the URL-media auto-boot path on the web.
- **JS / WASM bridge.** `object_eval(path, args_json, out_buf, size)`
  resolves the path, parses arguments from JSON, invokes the right
  read / write / call, and serialises the result back to JSON. JS
  reaches it through the mailbox (`src/core/mailbox/mailbox.h`, exposed
  via the lone `_get_mailbox` export): a request ring the page writes
  and the worker's `shell_poll()` drains every tick, and an event ring
  the answers come back on, each carrying its request's id.
  `Atomics.waitAsync` + `emscripten_atomic_notify` carry the wake-ups —
  no polling. The thread-affinity guard
  (`EMU_THREAD_CHECK`, [`job/job.md`](../job/job.md)) enforces that
  `object_eval` only runs on the emulator pthread, never via direct `Module.ccall` from the main thread. JS
  callers see numbers, strings, lists, and `{error: "…"}` shapes —
  never raw exit codes. See [`web.md`](../../../guide/web.md) for the wire layout
  and protocol.
- **Which thread runs a leaf.** Always the emulator thread. A script runs
  as a job (`src/core/job/job.h`): a Lua coroutine that the emulator
  thread's drain resumes one step at a time ([job.md](../job/job.md)), so
  its `node_get` / `node_set` / `node_call` are plain C calls on that
  thread and a leaf's author never sees another thread: guest state is
  reachable without locks. A leaf whose cost is the size of a file — flagged
  `io` (above) — hands its work to the I/O worker through `io/io_leaf.h` and
  answers later (`mailbox_result_defer` / `mailbox_result_complete`); the worker
  touches host files only. What a leaf prints goes through `out.h`
  (`out_printf`, never `printf`) to the client whose request it is.

  **The result contract** (what `gsEval` in `app/web2/src/bus/emulator.ts`
  resolves to): a value is the result; `null` is **only** a successful
  method that returns nothing (VK_NONE); every failure is an
  `{error: "…"}` object — the core's VK_ERROR message, or, for a failure of
  the bridge itself (module not ready, a thrown request), the same shape
  with `transport: true`. A result larger than the mailbox's limit
  (`GS_MBX_RESULT_MAX`, 256 KB) is such an error too, naming its size and
  the limit; it is never truncated. So `r !== null` is never a success
  test (an `{error}` satisfies it): use `gsOk(r)` for "did it work", `r === true`
  for a VK_BOOL method, and a shape check for a read. `gsErrorText(r)`
  gives the reason. A shell statement such as `machine.cpu.d0 = 1` is
  **not** an `object_eval` path — write an attribute by passing the value as
  the single argument: `gsEval('machine.cpu.d0', [1])`.

  **The JSON wire form** (every JSON the core writes: `gsEval` results, job
  output and event records, and the logger's JSON lines, all through
  `src/core/json_escape.h`) is always valid UTF-8. A well-formed UTF-8
  sequence in a string goes as itself; any other byte at or above `0x80` —
  guest text is MacRoman (file and volume names) — goes as `\u00XX`, its
  Latin-1 code point, so a consumer that wants the MacRoman bytes back
  maps each such code point to its byte. An integer is a bare JSON number
  at its full width, values above 2^53 included (a JavaScript reader
  loses precision there; read such a value as text if that matters). A
  hex-flagged integer (`VFLAG_HEX`, or a logger field declared hex), signed
  or unsigned, is instead one shape: a string holding its REPL text
  (`"0x1f"`, `"0xffffffff"` for -1 at width 4). A non-finite float is
  `null`.
- **Inspector UI.** The browser inspector panel reads the tree through
  each node's `meta.members` (one call per node: every member's kind,
  type, doc and value) and renders the results. No bespoke inspection protocol; the panel is just another
  caller.

There is no separate "shell command framework" or "JS API" layer. Each
caller is a thin adapter that translates its native input (typed line,
JSON-RPC-shaped message, Lua proxy access) into a node operation.

### 4.2 Adding a new class

The pattern is the same regardless of whether the class is a process-
singleton or cfg-scoped:

1. **Declare the class** alongside the subsystem that owns it (e.g.
   `src/core/peripherals/foo.c`). Define a static `member_t` table
   covering attributes, methods, and any child sub-classes; wrap it
   in a `class_desc_t` named after the path segment.
2. **Implement getters / setters / methods** as plain C functions
   matching the framework's signatures. Read instance state through
   `object_data(self)`; emit `value_t` results. Method bodies trust
   the framework's validation contract — for any parameter declared
   with a concrete kind they read `argv[i]` (or `argv[i].u`,
   `argv[i].s`, …) directly without re-checking `argc`, kind, width,
   non-emptiness, or enum membership. Bodies still own *semantic*
   checks — value ranges that depend on runtime state ("HD already
   attached at id %d", "frequency must be a power of two") — and
   discrimination on `VK_ANY`-kind slots. An attribute that only reads
   one field of the object's block is no function at all but an
   `.attr` fragment that reads it by offset (`OBJ_U8_GET`, `OBJ_U16_GET`,
   `OBJ_U32_GET`, `OBJ_U64_GET`, `OBJ_INT_GET`, `OBJ_BOOL_GET`; a field
   shown at another width or read as a flag, `OBJ_UINT_GET_W` and
   `OBJ_FLAG_GET`); one computed from the block is `OBJ_BLOCK_GETTER`.
3. **Attach the object** at the right lifecycle point — for a machine
   object, give the class build operations (`object_build_ops_t`:
   `construct`, and `children` / `connect` / `destroy` as needed, with a
   `params_size`), a lifecycle (`object_life_t`) if it has state to save,
   power on or reset, and emit it from its parent's `children`
   ([Building a machine](#34-building-a-machine)). Callbacks that only cast
   `self` to the device's type and call its function are generated, not
   written: `OBJECT_LIFE_SAVE_LOAD`, `OBJECT_LIFE`, `OBJECT_LIFE_POWER_ON`
   and `OBJECT_LIFE_POWER_ON_RESET` stamp the table (further arguments
   are its other slots), `OBJECT_THUNK` / `OBJECT_CP_THUNK` one slot,
   `OBJECT_DESTROY_WITH` the destroy, and `PARAM_FIELDS(tbl)` fills
   `fields` / `n_fields`; `scripts/check-object-macros.py` (the hygiene
   job) flags a written-out copy. For process-singletons, add
   a small `foo_class_register` and call it from `core_init`. A collection is a `collection_desc_t` plus, when
   its entries are objects of their own, an `object_cache_t`.
4. **Register any built-in aliases** the class wants to expose
   (`alias_register_builtin`); idempotent, so safe under repeated
   inits.
5. **That's the whole change.** The shell, the JS bridge, tab
   completion, scripts, and the inspector pick the new class up
   automatically because they all walk the same tree.

A subsystem that wants to expose state and a few operations typically
ends up writing about 50–100 lines of class boilerplate plus the
attribute/method bodies it would have written anyway. Argument
validation that used to dominate the first few lines of every
method body now lives in the slot declaration (one line per
parameter) and is shared by every caller.

## 5. Checkpointing

A checkpoint is the tree written down: the description holds every
object's construction parameters by path, and each object's block is found
by its path ([checkpointing.md](../checkpointing.md)). An object takes part
through the save, load and check hooks of its class's life
(§3.4.2); the build engine makes the saved machine from the description
exactly as a boot makes one (§3.4).

## 6. Testing

- `tests/unit/suites/object_api`, `object_parse`, `object_resolve`,
  `object_value`, `object_method`, `object_named_args`, `object_meta`,
  `object_alias`, `object_lifecycle` and `object_invalidate` cover the
  substrate; `shell_complete`, `shell_print` and `shell_highlight` the
  shell over it.
- `object-*` integration rows (`object-toplevel`, `object-class-registry`,
  `object-model-reorg`, `object-eval`, `object-expr`, …), `shell-class`,
  `machine-lifecycle` and `machine-config-validation` run it on machines.

## 7. Known debts

None recorded.

## 8. See also

- [lua.md](../lua/lua.md) — the Lua bridge, the terminal's command
  lines and Lua lines, conditions and templates.
- [ARCHITECTURE.md](../../../guide/ARCHITECTURE.md) — overall code organisation.
- `src/core/object/object.h` — the substrate contract, with detailed
  docstrings on every public function.
