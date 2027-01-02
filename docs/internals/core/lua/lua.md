# Lua scripting

`src/core/lua/` embeds Lua 5.4 (vendored under `third-party/lua/`, MIT) as
the script language and binds the object tree to it.  A script is a plain
Lua file; what makes it an emulator script is that the tree's root children
are its globals.

```lua
local mac = dofile("../lib/mac.lua")

machine.boot{model = "iix", ram = 8192, video_card = "mdc_8_24", rom = vars.ROM}
machine.rtc.time = 3000000000
machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
machine.scheduler.run(40000000)
local spent = mac.wait_match("goldens/iix-7.0.1-finder.png", 900000000, 20000000)
assert(machine.screen.source.width == 640, F"width ${machine.screen.source.width}")
echo(F"pc=${machine.cpu.pc:08x} spent=${spent}")
quit()
```

Lua is the one script language: files, the terminal's and the daemon's
lines (a line is either a **command line** in argument mode or a Lua chunk,
see "The terminal"), breakpoint conditions and logpoint templates.

## 1. Responsibilities & design

Lua is the one script language. The binding is generic: it knows no class
and no machine, only the object model, so every node, attribute and method
the tree has is reachable from Lua as it is declared (§4), and a new class
needs no binding work. Values cross the boundary by one conversion table
(§3.1). Every script entry runs as a job on the emulator thread
([job.md](../job/job.md)), so a tree call that runs the machine suspends
the script rather than blocking the thread.

## 2. Key types & files

| File | Purpose |
|------|---------|
| `gs_lua.h` | The runners (`gs_lua_run_file`, `gs_lua_run_source`, `gs_lua_run_line`), `vars`, the interrupt, the error reporter, the terminal's classification, conditions and templates |
| `gs_lua.c` | The state, the node proxies, the value conversions, the `gs` module's C half, `require`, the hooks, job tasks (`job_glue_task_*`) |
| `gs_lua_lib.lua` | The library's Lua half (`gs.try`, `F"…"`, templates), the terminal's command form (`gs.shell_line`), the shell spelling of conditions and templates; embedded by `gs_lua.mk` through `scripts/bin2c.py` |
| `lib/<name>.lua` | The libraries, one file each: `gs.<name>`, loaded on first use (§3.7); embedded the same way |
| `gs_lua.mk` | The rule for the embedded header, included by both builds and the `lua_bridge` unit suite |

Entry points: every `REQ_SCRIPT` -- a terminal or daemon line, a headless
stdin statement, the headless `script=` file (posted as
`dofile("path")`) -- runs as a **job** whose task is a coroutine running
`gs.shell_line(text)` (see "Jobs").  `shell.run(line)`, `shell.eval(text)`,
`shell.lua(text)` and `shell.script_run(path)` run as jobs too when a
client's request asks for them (`gsEval('shell.run', [text])` in the page: the
promise resolves when the script has ended); called by a script, they run on
the calling stack instead, without suspending, as the debugger's conditions
and templates do.  `shell.lua(text)` is the terminal's Lua path without the
classification (`gs.shell_lua`): an expression's results print exactly as
they do at the terminal, and `$name` aliases read.  `shell.eval(text)`
runs a chunk and prints nothing.

## 3. Behaviour

### 3.1 Values

| Tree → Lua | Lua → tree (against the declared slot) |
|---|---|
| `VK_NONE` → `nil`; inside a list, `gs.none`, so sequences have no holes (`gs.is_none`) | `nil` or `gs.none` → none |
| bool, int, uint → boolean, integer (64-bit) | boolean, integer → bool, int (the validator's width-checked int/uint reinterpretation applies: `pc = -1` stores `0xFFFFFFFF`) |
| float → number | a non-integral number → float |
| string, bytes → string (byte-safe) | string → string, or the enum the slot declares |
| enum → its label | — |
| list → a **1-based** sequence | a sequence → list |
| map → a table whose `pairs` keeps the tree's insertion order | a table with string keys → map (the order kept when the table came from the tree) |
| object → a proxy | a proxy → the object it names |
| error → raised | a function → refused |
| — | `gs.bytes(int, width)` or `gs.bytes(string)` → bytes |

Lua integers are signed 64-bit, so an unsigned tree value of 2^63 or more
(a 64-bit counter, an 8-byte attribute) arrives negative: compare such values
with `math.ult(a, b)`, not `<`, and format them in hex
(`("%x"):format(v)` shows the bit pattern).  The tree side is unchanged; only
the Lua view wraps.

Widths and the hex display flag do not survive into a Lua integer; a script
formats explicitly (`("%08x"):format(pc)`, `gs.hex(pc, 8)`, `F"${pc:08x}"`)
and `gs.fmt("machine.cpu.pc")` gives the plain text the old `${…}` spliced.
Lua 5.4's bitwise operators bind tighter than its comparisons, the same
reading the shell language chose, so `sr & 0x2000 == 0x2000` means
`(sr & 0x2000) == 0x2000`.  `~` is xor and `^` is exponentiation.

### 3.2 The library

Made by `gs_lua.c` and `gs_lua_lib.lua`; everything a script needs beyond
Lua's own `string`, `table`, `math`, `utf8`, `coroutine`, `luadebug` and
what remains of `os`: `os.clock`, `os.time`, `os.date`, `os.difftime` and
`os.getenv` (`exit`, `execute`, `remove`, `rename`, `tmpname` and
`setlocale` are removed).  `os.time` and `os.date` read the host clock, so a
test that must be deterministic reads the guest's (`machine.rtc.time`) instead.  No
`io` beyond `io.write` (host files are `files`); `require` finds no C
modules (`package.cpath` is empty and `package.loadlib` removed).

| Name | Meaning |
|---|---|
| `echo(...)`, `print(...)` | the arguments' text, space-separated, one line, to the client whose script this is |
| `quit()` | end the script and ask the platform to stop (exit code 0) |
| `vars.NAME` | the `--var NAME=VALUE` definitions (strings; `nil` when unset); `vars.TMP_DIR` is `"tmp"` |
| `dofile(path)`, `require "a.b"` | relative to the running file's directory; `require` maps dots to directories and appends `.lua` |
| `gs.try(fn, fallback)` | `fn()`'s result, or `fallback` (called with the error when it is a function) when it raised |
| `gs.ok(fn)` | true when `fn()` ran without raising |
| `gs.truthy(fn)` | what the old `!call(...)` tested: false when `fn()` raised or returned nil, false, 0, "" or an empty table |
| `gs.str(v)` | a value as the old `${…}` spliced it: a list as `[a, b]`, a map as its compact JSON, nil as the empty string; `tostring` of a tree map is the same |
| `F"text ${expr} ${expr:08x}"` | a template filled from the caller's locals, parameters, upvalues and the globals; `:spec` is a `string.format` spec |
| `gs.template(s)` | the compiled template, a function of an environment table |
| `gs.bytes(v, w)` | a bytes value, big-endian; `gs.bytes("…")` the string's bytes |
| `gs.hex(v [, width])`, `gs.contains(s, needle)` | formatting, and a plain substring test (over a list, whether an item is `needle`, as `files.identify(p).fits`) |
| `gs.fourcc(v)`, `gs.pstr(addr [, max])`, `gs.cstr(addr [, max])`, `gs.mem(addr [, width])` | guest structures for logpoint templates: a four-character code, a Pascal string, a C string, a 1/2/4-byte big-endian read; logical, through the CPU's translation (`machine.memory.peek` with `space="logical"`), so on a PowerPC machine they read what the code sees at the live MSR[DR], not physical memory, and an untranslated address raises |
| `gs.lisa.cursor()`, `gs.lisa.mouse_to(x, y)` | a Lisa's cursor: where the running system keeps it (`x, y, "los"` under the Office System, `"macworks"` under MacWorks; `nil` and the reason elsewhere), and placing it on a screen pixel by relative `mouse.move` deltas, running the machine until it is there, to the pixel (an error where no probe applies). The COPS takes no absolute position, so this is the Lisa's `"global"` move |
| `gs.node(path)` | what a path names (a proxy, or an attribute's value); `gs.path(p)`, `gs.is_node(x)` |
| `gs.list(x)`, `gs.map(t)` | a collection or list read as a sequence; a table tagged as a map value (so a call passes it positionally, and `gs.str` renders it `{}` when empty) |
| `gs.fmt(path)` | the attribute's plain text |
| `gs.aevt` | the guest's applications, asked for things and told to do things with Apple events (§3.7.1) |
| `gs.none`, `gs.is_none(v)` | the in-list spelling of none |
| `gs.quit_signal`, `gs.interrupt_signal` | the values `quit()` and Ctrl-C raise; `gs.try` re-raises them, a plain `pcall` that swallows one is re-interrupted at the next hook |

**Two pitfalls of `F`.**  It reads the caller's locals with `luadebug.getlocal`
and the function's upvalues with `luadebug.getupvalue`; a module-level
local that the function names *only inside the template* is not an upvalue
of that function and reads as `nil`.  Name it in code too, or spell the
message with `..`.  And `return F"…"` is a tail call: the caller's frame is
gone when `F` runs, so its locals read as `nil`.  Write `return (F"…")`,
which Lua does not tail-call (the converter emits that form).

### 3.3 Jobs

A job's task is a coroutine (`job_glue_task_new`) that the drain resumes
one step at a time (`docs/internals/core/job/job.md`).  The bridge suspends
it after a tree call that started a mode the client waits for
(`machine.scheduler.run(N)`), while a deferred I/O answer is outstanding, and when
its 4 ms time slice is spent (the count hook, every 1000 instructions);
the drain resumes it when the wait is over.  So `machine.scheduler.run(n)` returns
when the run has ended, headless and in the browser alike (a bare
`machine.scheduler.run()` differs: headless it returns when the machine stops,
in the browser at once, the machine running on), a deferred leaf's call returns the work's own
answer, and a computing script leaves the machine running.  Only the
task's own coroutine suspends for the drain, and only where Lua can yield:
`dofile` and `pcall` / `gs.try` can, a `require` at load time, a
`string.gsub` callback and a coroutine the script made itself cannot (a
tree call there does not defer, and waits for its mode by running frames
where the platform has a frame runner).

### 3.4 The terminal

Each line the terminal or the daemon sends (`gs.shell_line`) is classified
once (`gs.classify`, nothing evaluated):

1. A **command line**: the head is a tree path (`machine.cpu.pc`,
   `machine.floppy.drive[0].insert`), a command word (`ls`, `run`, `stop`,
   a `shell.command.add` declaration) or `$alias`, and what follows is
   nothing, `= value`, or -- after a method, unless it starts with `(` or
   `:` -- argument-mode words.  A bare head reads (a method is called) and
   prints the value as the tree formats it (hex for an address, a table for
   an object); `path = value` assigns, the value an expression or a bare
   word naming nothing (an enum label: `machine.scheduler.mode = turbo`).
   Arguments are positional words and `name=value` (no spaces at `=`):
   `"..."` with `${expr}` filled from the globals (a template slot, like a
   logpoint's `message`, keeps its text raw), `'raw'`, `(lua expr)`,
   `$alias` (with a path continuation), and bare words -- `true`, `false`,
   `none`, numbers (`0x10`, `-3`, `1.5`, `0o17`, `17u`, `$1F`: the literal
   parser's grammar, `src/core/object/parse.c`), else strings; a
   `{name=value, ...}` map is one word.  A `$` before a digit is a hex
   number, before a name an alias or binding.  On an assignment's
   right-hand side the literal parser reads what Lua cannot (`= 0o17`).  A `#` or `--` at the start or after a blank,
   outside quotes, starts a comment; a backslash escapes the next byte,
   inside quotes or not.

   Where a line's comment starts and where each argument word begins and
   ends is defined once, by the C lexer (`src/core/shell/syntax.c`):
   `gs.shell_line` asks it (`gs._lex`, `gs._args`) and only evaluates the
   words it is given, and the highlighter and completion read lines with
   the same functions, so a line colours and completes as it runs.  The
   shared corpus `tests/unit/support/shell_corpus.h` pins the split and
   which words are numbers (`parse_number_end`, the literal parser's own
   span); both the C suite (`shell_highlight`) and the runner's
   (`lua_bridge`) check it.
2. Anything else is **Lua**: tried as `return <line>` first, so an
   expression prints its results (`machine.cpu.pc + 4`), then as a
   statement.  `$name` in a Lua line reads the alias of that name (`$pc`),
   else the global.  A bare word naming a global function is called
   (`quit`); one naming nothing is an error.  A method followed by `(` is a
   Lua call (`machine.memory.poke.l(a, v)`).

A line whose first word is a Lua global is Lua, so a script's function of
the same name shadows a command -- except a root method the library also
defines as a global (`echo`), when the line has no Lua reading: `echo hello
world` and `echo "a b" c` are the method's argument form, `echo "x"` and
`echo(1, 2)` Lua calls.  A Lua chunk that does not compile because
the input ended (`for i = 1, 3 do`) asks for another line
(`gs.needs_continuation`, the daemon's statement assembler and the page's
Enter key); a command line never does.  `shell.highlight` colours the two
forms as they run (`highlight.c`: argument-mode classes for a command line,
a Lua lexer's for a chunk, tree paths resolved against the live tree) and
`shell.complete` completes tree paths, arguments and aliases.

Text of several lines (a paste in the page; `shell.run` with newlines) is
cut into statements the way the daemon's assembler cuts its input: line by
line, a line joining the one before while that is an open Lua chunk.  The
statements run in turn and the first that fails ends the block, unless
every one is Lua and the whole text compiles as one chunk, which then runs
as that chunk (its `local`s carry over).  `gs.needs_continuation` of such
text asks for its last statement.

### 3.5 Conditions and templates

A breakpoint condition and a logpoint message are text a person typed, in
the spelling the terminal shares with the old shell: `$name` reads an alias
(or a global), `&&` `||` `!=` `!` are the C operators.  `gs.condition`
translates a condition once into `return (...)` and compiles it (an error
at `machine.debug.breakpoints.add` is "invalid breakpoint condition '...': why");
each hit calls it non-yieldably, and false, nil, 0 and none are false, an
error true (so a typo does not swallow hits).  `gs.shell_template` compiles
a template once: `${expr}` and `${expr:08x}` as in `F`, `$name` and a bare
tree path keeping the tree's text, the per-fire bindings `value` and `addr`
reading as hex and `size` as a number.  `gs.template_check` (C:
`gs_lua_template_check`) compiles one and says why it does not, which
`machine.debug.logpoints.add` refuses; a `${}` that fails only when it runs
reads as `error: <why>`, the chunk name and line stripped.
`shell.expand(text)` expands one against the globals.  An alias is read when the code runs, so adding or
removing one takes effect at once.

### 3.6 Interrupts and failures

`shell.interrupt` (Ctrl-C in the three clients) and a job cancel unwind the
running chunk at its next instruction-count hook with
`gs.interrupt_signal`.  A failed chunk is reported through
`script_report_error` (`src/core/shell/report.c`: an error annotation in a
job's record stream; stderr outside one) as its message, and a traceback
when a file's code was running, and `script=` exits 1.

### 3.7 Libraries

`src/core/lua/lib/<name>.lua` is the library `gs.<name>`.  The file is a chunk
that returns a table.  The build embeds every file of the folder
(`gs_lua.mk`), and `gs`'s `__index` (`gs_index`) runs the one a script first
names and keeps the result as `gs.<name>`; a name without a file is `nil`.
Adding a library is adding a file.

What belongs in one: combining what the tree already offers, for any script to
use.  A device, anything that must be fast, and state the emulator owns or
checkpoints is C, with its place in the tree; a helper only our tests use is in
`tests/integration/lib/`.  Users' scripts rely on a library's names, so each
is documented and tested, and its names are not changed lightly.
`help` and completion read the tree and do not show `gs.*`.

**Waiting for the guest.**  A library called from the browser's terminal
usually finds the machine running, and must leave it so:
`machine.scheduler.run(n)` replaces the run in progress and the machine stops
when `n` is spent.  `gs._yield()` gives up the rest of the script's slice, so a
loop around it lets the machine run on and looks again after the next frame;
`gs._can_wait()` says whether the script can be suspended at all (not in a
condition, a template or a coroutine the script made).  A stopped machine,
which is what a headless script has, is run in slices and is stopped again at
the end.

#### 3.7.1 `gs.aevt`

`lib/aevt.lua`, over the transport of
[ppc_appleevents.md](../network/ppc_appleevents.md).

```lua
local finder = gs.aevt.app("Finder")
finder.startup_disk.name:get()                    --> "Macintosh HD"
finder.startup_disk.items.every.name:get()        --> a list
finder.startup_disk.items["SimpleText"]:open()    -- launches it
```

| Name | Meaning |
|---|---|
| `gs.aevt.app(port [, machine])` | The application as a reference; browses when the port is not known yet. `machine` is needed when several Macs have one |
| `ref.<property>`, `ref:prop(code)` | A property, by name or by four-character code |
| `ref.<class>[n]`, `["name"]`, `.every`; `ref:elements(code)` | Elements: by number (-1 is the last), by name, all of them. `ref.<class>(x)` is `[x]` for an element called `every` or `count` |
| `ref.<class>.count` | How many (`core/cnte`) |
| `ref:get()`, `ref:set(v)`, `ref:open()` | `core/getd`, `core/setd`, `aevt/odoc` |
| `gs.aevt.quit(port [, machine])`, `gs.aevt.restart([machine])`, `gs.aevt.shutdown([machine])` | `aevt/quit`; the Finder's `fndr/rest` and `fndr/shut` |
| `gs.aevt.ask(port, event [, {budget, machine}])` | Any event as text (ppc_appleevents.md §3.4.2): the reply map and its `errn`. `budget` is in guest instructions |
| `gs.aevt.browse()` | Look again: a list of `{name, machine, type, auth_required}` |

- A reference holds an object specifier; making one sends nothing. `.count`,
  the methods and the functions send one event each and wait for its reply.
- `get` answers plain values: strings, numbers, booleans; of `.every` always a
  list; an object as a reference; a point as `{x, y}`, a rectangle as
  `{left, top, right, bottom}`, a version as its short string; any other bytes
  as `{type, hex}`. `set` takes the same, except a rectangle and a version.
- A failure raises an error whose text names the reference; its `errn` is the
  guest's error number. `ask` raises only when there was no reply.
- The names (`CLASSES`, `PROPS`) are those the System 7.5 Finder was seen to
  answer. Where there are none to answer for, `.every` is error -1728.
- Each event is forgotten once it has settled, whatever the outcome, so the
  connection's 256 places do not run out.

## 4. Object-model / shell surface

**Root children are globals.** `machine`, `files`, `shell`, `log`,
`checkpoint`, `recorder`, `pacing`, `catalog`, `appletalk`, and the root
verbs (`find`, `objects`, `attributes`, `methods`, `help`, `time`) resolve
through the global table's `__index` whenever the name is not a Lua global.
The scheduler and the debugger are the machine's (`machine.scheduler`,
`machine.debug`).  Declaring a global that names a root object is an error,
so a script cannot shadow `machine` by accident.  Lua's own `debug` library
is reachable as `luadebug`; the global `debug` is not bound.

**Node proxies.** `machine`, `machine.cpu`, `machine.floppy.drive[0]` and
`machine.debug.breakpoints.entries` are proxies: userdata holding path text, not a
node.  Indexing one appends a segment and resolves the path:

| The path names | You get |
|---|---|
| an object, a named child, a collection entry | another proxy (the entry is validated: an empty slot raises) |
| an index-less collection | a proxy; `#entries` is its count, `gs.list(entries)` its entries |
| an attribute | its value, read now (`node_get`) |
| a method | a callable proxy |

Because a proxy holds text, `local d = machine.floppy.drive[0]` survives a
`machine.boot` the way an alias does, and re-resolves on each use.  Path
indices stay what the tree calls them (0-based ids, `["key"]` keys);
`drive[0]` is a path, not a Lua table.  `tostring(proxy)` is its path; two
proxies are equal when their paths are.

**Writes.** `machine.cpu.d0 = 0x1234` is `node_set` with the converted value
and the attribute's own validation (widths, enums, read-only).

**Calls.** `machine.floppy.drive[0].insert("x.img", false)` is `node_call`
with positional arguments.  When the last argument is a table whose keys are
strings, its entries are the **named arguments**, bound by `node_bind_args`
against the declared slots: `machine.boot{model = "plus", rom = vars.ROM}`,
`machine.debug.logpoints.add{addr = pc, message = "hit"}`, `probe.add(2, 3, {scale = 10})`.
A map that must travel positionally is a value, not named arguments, when
it came from the tree or is tagged with `gs.map(t)`.  Validation, defaults
and enum coercion happen in `node_call` exactly as for every other caller.

**Errors.** A `VK_ERROR` from any node operation is raised as a Lua error
whose value is a table `{text = "...", kind = "error"}` with a `__tostring`;
`pcall` catches it, `gs.try` wraps that, and an uncaught one ends the script
with its text and a traceback through the shell's error reporter.  A
condition does not see an error as false: `if machine.nosuch then` raises.

## 5. Checkpointing

Nothing. The Lua state, its globals and the jobs running in it are host
process state, not machine state; a checkpoint carries none of them.

## 6. Testing

`tests/unit/suites/lua_bridge` attaches a probe class to the root and runs
chunks against it: both value directions, named arguments, errors, the
globals rule, `vars`, the library, quit and interrupt; `gs.aevt` against a
network and a machine made of Lua tables, both its waits included.
`tests/integration/aevt-objects` runs it against a System 7.5 Finder, and
`tests/e2e/web2-specs/terminal-aevt.spec.ts` in the browser's terminal.
`tests/unit/suites/shell_highlight` checks the classification and the
colouring of both forms.  `tests/integration/shell-terminal` drives the
terminal's forms through `shell.run`; `object-logpoint`, `object-debug` and
`lisa-debugger` the debugger's conditions and templates; every other
integration test is a `test.lua`, with `tests/integration/lib/mac.lua` the
suite library.

## 7. Known debts

None recorded.

## 8. See also

- [job.md](../job/job.md): jobs, tasks and the emulator thread.
- [object-model.md](../object/object-model.md): the tree the binding reflects.
- [log.md](../debug/log.md): logpoints, whose conditions and templates are Lua.

## Appendix A. Porting a `.script` file

`scripts/script-to-lua.py` converts a script in the shell language (`let`,
`def`, `if … { }`, `include`, `${…}` in every string, the `.script` files)
to Lua; what it cannot map confidently it marks
`-- PORT:`.  What a port has to watch for: a list read from the tree is
1-based (`walk.steps[0]` → `[1]`) while path indices stay what the tree
calls them (`drive[0]`); a bare path the old language ran as a
zero-argument command (`machine.cuda.i2c.digitizer.pattern`) is a call; the old
`!call(...)` is `gs.truthy`; Lua's `assert` reports its message without the
old `ASSERT FAILED:` prefix; a `let` inside a loop or `if` body that names a
binding of the enclosing function rebinds it, so it is an assignment in
Lua, never a new `local`; and a top-level binding that a function defined
above it reads must be declared before that function.
