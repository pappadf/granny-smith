# Granny Smith Project Style Guide

This document describes the coding, formatting, and documentation conventions for the Granny Smith project. All contributors should follow these guidelines to ensure consistency and readability.

## 1. Source Code

### 1.1 General Formatting

- Use the formatting rules specified in `.clang-format`

### 1.2 Compiler Extensions

The project builds with GCC and Clang only (the WASM build is Clang, via
Emscripten's `emcc`; the headless build defaults to GCC — `CC := gcc` in
`Makefile.headless` — and builds with Clang too), and relies on GNU C extensions where they buy
something real: the `, ##__VA_ARGS__` comma swallow in variadic macros
(`GS_ASSERTF`, `LOG`), `__builtin_*` intrinsics, and `-std=gnu11`.  No portability shim is kept for
other compilers.

### 1.3 Naming Conventions

- Use `snake_case` for identifiers: `parse_header()`, `file_info`.
- Use hyphens for multi-word file names of scripts and tools (`scripts/fetch-test-data.sh`, not `fetch_test_data.sh`).
- Constants and macros are `ALL_CAPS_WITH_UNDERSCORES`.
- Prefix internal/private functions with `static` and, if needed, a module prefix: `static int hqx_decode_byte(...)`.
- The `gs_` prefix is used only where it is needed to avoid a collision with
  a standard or library name (`gs_strdup`, `gs_assert_fail`); never
  otherwise.  A name takes its module's prefix instead (`source_read`,
  `mailbox_drain`, `out_printf`), and everything else (`checkpoint_t`,
  `status_t`, ...) is unprefixed.  Uppercase `GS_` macros, environment
  variables and build flags are unaffected.  The `gs_` names that remain,
  and the name each one avoids:

  | Name | Avoids |
  |------|--------|
  | `gs_strdup` | POSIX `strdup` |
  | `gs_assert_fail`, `gs_assert_failf` (and the file `gs_assert.h`) | `<assert.h>`'s `assert` / `__assert_fail` |
  | `gs_grow` (`vbuf.h`) | nothing — by this rule it should be `vbuf_grow`; rename on touch |

  `gs_lua_*` (`src/core/lua/gs_lua.h`) is not such a name: `gs_lua` is the
  module's prefix, as `vbuf_` or `mailbox_` are.

- The enumerators of a kind/discriminator enum carry a short prefix derived
  from the type's name: `VK_*` (`value_kind_t`), `MK_*` (`member_kind_t`),
  `AK_*` (`alias_kind_t`).  Flag bits get their own,
  distinct prefix (`VFLAG_*` for the value display flags), so a kind and a
  flag on the same struct never read alike.
- Global variables: `g_` for a variable shared across translation units
  (defined without `static`, declared `extern` in a header), and only for
  that: a file-scope or function-local `static` never takes `g_`, and is
  named `s_` instead.  Constant tables and descriptors are not variables
  and take neither prefix.  Objects that a declaring macro defines
  (`LOG_GATE`'s `log_gate_<id>`, `LOG_EVENT`'s descriptors) are named by
  the macro.  `scripts/check-global-names.py` enforces the `g_` half.
- No identifier starts with an underscore.  A macro-local temporary that
  must not capture a caller's name takes a trailing underscore instead
  (`ea_` in `cpu_ops.h`).

### 1.4 Comments

- Use `//` for short, inline comments.
- Keep comments up-to-date and relevant.
- For every significant statement or calculation, add a concise one-line comment explaining the purpose or reasoning behind the code—not just restating what the code does, but *why* it is done. This helps future readers understand the intent.
  - Example:
    ```c
    static int sum_positive(int *arr, int n) {
        int sum = 0;
        for (int i = 0; i < n; ++i) {
            // Only add positive numbers to the sum
            if (arr[i] > 0)
                sum += arr[i];
        }
        return sum;
    }
    ```
- Every function should have a one-line comment immediately above it describing its overall purpose or effect, not just repeating the function name or signature. Example:
    ```c
    // Copies up to 'cap' bytes from 'src' to 'dst'
    static size_t copy_bytes(const uint8_t *src, uint8_t *dst, size_t cap) {
        size_t copied = 0;
        while (copied < cap && src[copied]) {
            dst[copied] = src[copied];
            copied++;
        }
        return copied;
    }
    ```
- Every structure definition should have a one-line comment immediately above it describing its purpose or what it represents. Example:
    ```c
    // Holds configuration options for the parser
    struct parser_config {
        int max_depth;
        bool strict_mode;
    };
    ```
- Leave at least one completely empty/blank line between consecutive function and struct declarations. This improves visual separation and makes it easier to spot declaration boundaries. For example:

  **Incorrect** (no blank line between declarations):
  ```c
  // Frees resources associated with a keyboard instance
  void keyboard_delete(keyboard_t* keyboard);
  // Saves keyboard state to a checkpoint
  void keyboard_checkpoint(keyboard_t *restrict keyboard, checkpoint_t *checkpoint);
  ```

  **Correct** (blank line between declarations):
  ```c
  // Frees resources associated with a keyboard instance
  void keyboard_delete(keyboard_t* keyboard);

  // Saves keyboard state to a checkpoint
  void keyboard_checkpoint(keyboard_t *restrict keyboard, checkpoint_t *checkpoint);
  ```

- In normal `.c` files (excluding *public* headers), prefer `//` for one-line and inline comments rather than `/* ... */`. Reserve `/* ... */` for multi-line comments or the file license/header block; public headers may still use Doxygen-style block comments for API documentation.

- **In general, do not remove or change existing comments, unless they are clearly wrong, or if you are fixing language errors or formatting.**
- Comments describe what the code **is** and **why**, never its history. Not "used to", "previously", "was changed to", "now does X (before it did Y)"; not dated notes, review-finding IDs or issue and PR numbers ("(#123)", "CORE-005"), bug-fix stories ("before the fix ...", "the old code ..."), or tombstones for what was removed. What changed, when and why belongs in git and the pull request. When the history carries the reason, state the reason in the present tense: not "this used to divide, so wide modes came out at half size" but "the factor multiplies: dividing would make wide modes half size". A test comment says what the test pins, not the defect it was written against. History narration is the one kind of comment that is removed on sight. `scripts/check-comment-history.py` (the Hygiene workflow) catches the common phrasings in `src/`, `tests/`, `scripts/`, `app/`, the build files and CI; a comment that must use one for what the code is (a ROM routine that "previously" set a flag) says so with `// lint-ok: comment-history: <reason>` (`#` or `--` in those languages).

### 1.5 File Structure

- Every C source and header (`src/`, `tests/`, `tools/`) must begin with a two-line copyright notice at the very top:
    ```c
    // SPDX-License-Identifier: MIT
    // Copyright (c) pappadf
    ```
  Scripts under `scripts/` carry the same two lines in their own comment syntax, after any `#!` line. The frontend's TypeScript/Svelte and the Makefiles are not required to. CI checks the C files and the scripts (the Hygiene workflow).
  The `SPDX-License-Identifier` tag is the machine-readable standard for license identification. The full MIT license text lives in the repository root `LICENSE` file — do **not** duplicate it in individual file headers.
- Each file starts with a brief file-level comment describing its purpose. Example:
    ```c
    // foo.c
    // Implements the Foo module for Granny Smith.
    ```
- Include guards in all header files. Example:
    ```c
    #ifndef FOO_H
    #define FOO_H

    // ...header contents...

    #endif // FOO_H
    ```

#### Include Ordering

Includes should be ordered consistently to ensure headers are self-contained:

1. **Own header** first (validates that the header is self-contained):
   ```c
   #include "module.h"
   ```
2. **Project headers** (alphabetical order):
   ```c
   #include "common.h"
   #include "log.h"
   #include "system.h"
   ```
3. **System headers** (alphabetical order):
   ```c
   #include <assert.h>
   #include <stddef.h>
   #include <stdlib.h>
   #include <string.h>
   ```

#### Section Comments

Use section comments to organize code into logical groups. Use the following format:

```c
// ============================================================================
// Section Name
// ============================================================================
```

Standard sections for header files (in order):
1. Includes
2. Forward Declarations (if needed)
3. Constants
4. Macros
5. Type Definitions
6. Lifecycle (Constructor / Destructor / Checkpoint)
7. Operations

Standard sections for implementation files (in order):
1. Includes
2. Constants and Macros
3. Type Definitions (Private)
4. Forward Declarations
5. Static Helpers
6. Memory Interface (if applicable)
7. Shell Commands (if applicable)
8. Lifecycle: Constructor
9. Lifecycle: Destructor
10. Lifecycle: Checkpointing
11. Operations (Public API)

Example header section comment:
```c
// === Includes ===
```

Example implementation section comment:
```c
// ============================================================================
// Static Helpers
// ============================================================================
```

#### Function Ordering in Implementation Files

- **Static helper functions** should appear BEFORE lifecycle functions
- **Memory interface callbacks** (read_uint8, write_uint8, etc.) should be grouped together
- **Lifecycle functions** should be ordered: `init` → `delete` → `checkpoint`
- **Public operations** should appear AFTER lifecycle functions

### 1.6 Other Conventions

- Avoid magic numbers; use named constants.
- A fallible call returns 0 (or a count) on success and a negative errno on
  failure, spelled by its `<errno.h>` name (`-EIO`, `-ENOMEM`), never as a
  number: errno is numbered differently under Emscripten (`EIO` is 29
  there).  `status_t` (`src/core/status.h`) is the typed spelling of the
  same values; a library with its own codes translates at a named bridge
  (`codec_errno`).  A sentinel that is not an error gets a named constant of
  its own, defined beside the function (`HEX_DIGIT_NONE`,
  `IMAGE_MOUNT_NONE`).  `scripts/check-return-status.py` rejects
  `return -1;` under `src/`.  An error-text out-parameter is
  `char *err, size_t err_len`.
- A code lint (`scripts/check-global-names.py`, `check-grow.py`,
  `check-return-status.py`) is silenced at one site, never wholesale, by
  `// lint-ok: <check>: <reason>` on the line or alone on the line above.
- An array that grows by doubling its capacity calls `gs_grow`
  (`vbuf.h`), which holds the overflow checks; the capacity may be a
  `size_t`, an `unsigned` (`uint32_t`) or an `int`.  A growth that is not
  plain doubling (clamped, linear past a size, parallel arrays sharing one
  capacity) is written out and says why with `// lint-ok: grow: <reason>`;
  `scripts/check-grow.py` enforces this.
- Use `bool`, `true`, `false` from `<stdbool.h>`.
- Free all allocated memory; avoid leaks.

### 1.7 Device module conventions

Rules that had been re-derived from scratch in four different files
before anyone wrote them down. The first is stated in full in
[`checkpointing.md`](../internals/core/checkpointing.md) under
"Blocks, by object path"; it is repeated here because that is not where
people writing a new device look.

**1. Plain data first, pointers last, `offsetof` as the boundary.**
A device struct puts its POD fields first and every pointer at the end, so
`system_write_checkpoint_data(cp, dev, offsetof(dev_t, first_pointer))` saves
the whole value region in one block and no host address ever reaches the
stream. A block is positional and carries no version field — a
build-ID mismatch is rejected outright — so **layout is free to change, but a
save and its restore must land in the same commit.** Mark the boundary in the
struct with a comment; several modules already do.  Name it once with
`CHECKPOINT_PREFIX(dev_t, first_pointer)` (`src/core/checkpoint.h`) and save
and restore it with `checkpoint_save_prefix` / `checkpoint_load_prefix`,
which also tag the block with the type's name.  A save and restore that walk
the same individual fields are written once, as a `*_CP_FIELDS(OP, …)` list
(`src/core/checkpoint.h`, "Field lists"), not as two hand-mirrored
sequences; existing hand-mirrored pairs are converted when the device is
next touched.  Extra reads on the restore side are fine when they are a
validation or skip pass, not part of the mirror.

**2. `scheduler_forget_source` in destructors, and nowhere else.**
Every `*_delete` that owns a scheduler-visible object calls it before `free`.
It also frees the event *types*, so on a live device it leaves the handles
the device keeps dangling — a live device that wants to cancel one event uses
`remove_event` instead. The
comment on `scheduler_forget_source` in
[`src/core/scheduler/scheduler.h`](../../src/core/scheduler/scheduler.h) carries
the warning that guards it.

A device registers its event types in its construct
(`scheduler_new_event_type`, `scheduler_new_unsaved_event_type` for one a
checkpoint never carries) and declares every one on its class
(`class_desc_t.events`, an `event_decl_t` table with each type's saved
bit): a saved event names its source by the object's path, a restore
refuses a pending event its source's class does not declare saved, and a
debug build asserts that every type registered is in the table.

Teardown runs after `scheduler_stop`, and the scheduler is destroyed last,
so no stale source pointer is reachable today; the call is still made in
every destructor so that no event type outlives its source.

**3. Three kinds of "this should not happen", and they are not the same.**
See `src/core/gs_assert.h` for the first two.

| situation | use | why |
|---|---|---|
| A correct program cannot reach this | `GS_ASSERT` | It is an internal invariant. Note `gs_assert_fail` **returns** — execution continues past the check — so it is a diagnostic, never a guard. |
| The guest asked for something legal that we do not model | `GS_UNIMPLEMENTED` | Name the missing function and stop. Equally true in a release build, which is why it is not an assert. |
| The guest wrote junk, or something illegal | `LOG(1, ...)` + a safe fallback | A guest must never be able to halt the emulator. `adb.c`'s `kbd_dequeue` and several converted sites in `scc.c` are the precedent. |

**A bounds check is none of the three** — it is an `if`. Both `assert` and
`GS_ASSERT` vanish under `GS_FAST` (the shipped build sets `-DGS_FAST
-DNDEBUG`), and `gs_assert_fail` returns anyway, so neither one prevents the
overrun it appears to guard.

**4. Tree placement: a named order weight, and one facade rule.**
A node attached under the root or the machine node takes its display weight
from `src/core/object/object_order.h` (`OBJ_ORDER_*`), never a literal;
siblings of equal weight fall to attach order (the build's).  The weight is
display order only: power-on and reset walk the tree in attach order
(`object_power_on_tree`).  Children inside one
device keep local small numbers.  A device's own node is the one the build
engine made for it, which its construct passes to the device's init and
the init claims (`object_claim(node, …)`; NULL when built alone); a node a
device makes itself takes `object_attach_new(parent, cls, data, name, label,
order)`, one call for new + label + order + attach.  A process-wide facade
(a node that exists with or without a machine) is attached by its module's
`<module>_init()` (`files_init`, `catalog_init`, …) called from `core_init`,
declared in `src/core/core_singletons.h`.

---

**5. Logging: one class per gate, levels on one scale, events for what is drawn.**
A logging file names the class it logs for (`LOG_CLASS(name, .role = "...")`,
or `LOG_USE_CLASS` / `LOG_SHARED` when another file defines it); the class is
the object-model class, so `log.set class=` and `role=` name it on any model.
A device with several instances logs with `LOG_OBJ(obj, ...)`. Levels follow
one scale: 0 error, 1 warning, 2 state change, 3 one record per transaction,
4 and up per byte or register. Something a view should draw or count (a
command, a frame, a state) is a declared event (`LOG_EVENT`) with typed
fields, its kind, and `from`/`to` when it is a message between two parties;
prose stays `LOG`. See `docs/internals/core/debug/log.md`.

## 2. Markdown Documentation

### 2.1 <a name="md-general-formatting"></a>General Formatting

- Use [CommonMark](https://commonmark.org/) compliant Markdown.
- Limit lines to 120 characters for readability.
- Use spaces, not tabs, for indentation.

### 2.2 Headings

- Use `#` for top-level, `##` for sections, `###` for subsections.
- Leave a blank line before and after headings.

### 2.3 Lists and Code Blocks

- Use `-` or `*` for unordered lists, `1.` for ordered lists.
- Indent code blocks with triple backticks and specify language when possible:
  ````markdown
  ```c
  int main(void) { return 0; }
  ```
````
