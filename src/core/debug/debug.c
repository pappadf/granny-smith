// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// debug.c
// Debugging, breakpoints, logpoints, and trace functionality.

// ============================================================================
// Includes
// ============================================================================

#include "debug.h"
#include "out.h"

#include "addr_format.h"
#include "alias.h"
#include "codec.h"
#include "common.h"
#include "cpu.h"
#include "cpu_internal.h"
#include "debug_data.h"
#include "debug_mac.h"
#include "display.h"
#include "display_class.h"
#include "fpu.h"
#include "gs_assert.h"
#include "gs_lua.h"
#include "host_file.h"
#include "log.h"
#include "mac_mem.h"
#include "memory.h"
#include "mmu.h"
#include "object.h"
#include "object_order.h"
#include "platform_hooks.h"
#include "ppc.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "event/event.h"

// Forward declarations — class descriptors are at the bottom of the file but
// debug_init / debug_cleanup reference them.
static const class_desc_t debug_class;
static const class_desc_t bp_collection_class;
static const class_desc_t lp_collection_class;
static const class_desc_t wp_collection_class;
static const class_desc_t debug_mac_class;
static bool debug_mac_world(void);
static const class_desc_t debug_mac_globals_class;

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

// ============================================================================
// Type Definitions
// ============================================================================

// What a combined trace entry refers to (trace_entry_t.kind).
typedef enum trace_entry_kind {
    TRACE_ENTRY_PC = 0, // `value` is a PC address
    TRACE_ENTRY_LOG = 1, // `value` is an index into the trace log buffer
} trace_entry_kind_t;

// Single trace entry: either a PC value or a log message index
typedef struct trace_entry {
    trace_entry_kind_t kind;
    uint32_t value; // PC address or log message index
} trace_entry_t;

// Log message stored in trace log buffer
typedef struct trace_log_msg {
    char *text; // Log message text (owned)
} trace_log_msg_t;

// Entries the exception trace ring keeps (struct debug)
#define EXC_TRACE_RING_SIZE 256

// Debugger state (opaque outside this file; see debug.h)
struct debug {
    bool active;
    int step;
    breakpoint_t *breakpoints;
    // A breakpoint stopped the machine at skip_pc: resuming lets that
    // instruction execute once instead of stopping on it again.  The skip
    // ends when that instruction has run (prev_pc, the start of the
    // instruction just executed, equals skip_pc), or is spent at skip_pc
    // itself when control comes back there before it ran (an interrupt
    // taken at the resume).  An operator write of the PC elsewhere drops it
    // (debug_pc_written).
    bool skip_pending;
    uint32_t skip_pc;
    uint32_t prev_pc; // where the instruction the next probe follows started
    logpoint_t *logpoints;
    // Per-instruction / per-access fast paths, rebuilt by index_breakpoints
    // and index_logpoints after every add or remove.  The step hook skips the
    // breakpoint walk unless the PC's bit is set in bp_pc_filter (a one-word
    // Bloom filter over the logical breakpoint addresses) or any physical
    // breakpoint exists; the two logpoint chains (linked through
    // lp->kind_next) let the step hook and the memory hook each walk only
    // the logpoints of their own kind.
    uint64_t bp_pc_filter;
    bool bp_any_physical;
    logpoint_t *pc_logpoints;
    int lp_calls_pending; // call-span returns awaited, across every pc logpoint
    logpoint_t *mem_logpoints;
    // A watchpoint (a stopping memory logpoint, in the list above) fired
    // inside the instruction in flight; debug_break_and_trace stops the
    // machine after that instruction and clears it.
    bool watch_hit;
    // Sparse stable id counters. Incremented on every
    // add; never reset, never recycled. The first allocated id is 0.
    int next_breakpoint_id;
    int next_logpoint_id;
    // Trace buffer for PC entries
    uint32_t *trace_buffer;
    uint32_t trace_buffer_size;
    int trace_head;
    int trace_tail;
    int trace_size;
    // Trace log message buffer
    trace_log_msg_t *trace_log_buffer;
    uint32_t trace_log_buffer_size;
    uint32_t trace_log_head;
    uint32_t trace_log_count;
    // Combined trace entries (PC + log references)
    trace_entry_t *trace_entries;
    uint32_t trace_entries_size;
    uint32_t trace_entries_head;
    uint32_t trace_entries_tail;
    // Object-tree binding — lifetime tied to debug_init / debug_cleanup.
    struct object *object; // root `debug` node
    struct object *bp_collection_object;
    struct object *lp_collection_object;
    struct object *wp_collection_object;
    struct object *mac_object; // debug.mac
    struct object *mac_globals_object; // debug.mac.globals
    struct object *find_object; // debug.find
    // machine.cpu, cached for the exception events (an A-trap rate lookup);
    // cleared by the object's invalidator when it is deleted
    struct object *exc_cpu;
    // The exception trace ring (debug.exceptions): this machine's last
    // EXC_TRACE_RING_SIZE exceptions, so a new machine starts empty
    exc_trace_entry_t exc_ring[EXC_TRACE_RING_SIZE];
    uint32_t exc_head; // next write slot
    uint64_t exc_count; // total events ever recorded
    // debug.mac.mode: auto, or the Macintosh views forced on or off
    int mac_mode;
};

struct breakpoint {

    uint32_t addr;
    addr_space_t space; // logical or physical address space

    // Optional condition expression — evaluated at each hit.  Breakpoint only
    // fires when the expression evaluates to true.  NULL = always fire.
    char *condition;

    // Hit counter — exposed via debug.breakpoints[N].hit_count.
    uint32_t hit_count;

    // A disabled breakpoint stays in the list but never stops (or counts).
    // Stored inverted so calloc's zero is "enabled".
    bool disabled;

    // Sparse stable id and the per-entry object_t that backs
    // `debug.breakpoints[id]`. The object is owned by this breakpoint;
    // freeing it fires invalidators on any held nodes.
    int id;
    struct object *entry_object;

    breakpoint_t *next;
};

// User fields one logpoint may declare (fields=), and calls it tracks at once
#define LP_USER_FIELDS_MAX 8
#define LP_CALLS_MAX       32

// Logpoint structure - like breakpoint but doesn't stop execution
struct logpoint {

    uint32_t addr; // start address of range
    uint32_t end_addr; // end address of range (inclusive), same as addr for single address
    addr_space_t space; // logical or physical (memory logpoints only; PC is always logical)

    // Kind: PC logpoints fire in the step hook; memory logpoints fire from
    // the memory slow path via g_mem_logpoint_hook.
    int kind; // enum logpoint_kind

    // Level of each record: it passes when <= the `logpoint` class's gate
    int level;

    // The logpoint as a log source (log.h): its own declared event, built
    // from name= / kind= / field= / fields= (lp_build_event), so a view draws
    // its records without a rule.  NULL for a watchpoint.
    log_event_t *event;
    log_event_t *end_event; // call=: the end of the call's span (its own site)
    char *name; // name=: the event's name ("logpoint" when not given)
    int ev_kind; // kind=: LOG_INSTANT / LOG_STATE / LOG_COUNTER
    char *value_field; // field=: the field holding a state's or counter's value
    int n_user; // fields=: user fields, each a fire-time template
    char *user_names[LP_USER_FIELDS_MAX];
    char *user_tmpls[LP_USER_FIELDS_MAX];
    uint32_t sample; // sample=: keep every Nth hit (0/1: every hit)
    bool call; // call=: a pc logpoint that also records the function's return

    // Calls in flight (call=): the return address each waits for, and its span
    int n_calls;
    struct {
        uint32_t ret; // return address
        uint32_t span; // the begin's span id
    } calls[LP_CALLS_MAX];

    // Optional message to display when hit
    char *message;

    // Hit counter for this logpoint
    uint32_t hit_count;

    // For memory logpoints, the physical page range bumped at install time
    // (to catch current aliases); only meaningful when has_phys_pages is set
    // (it is not for, e.g., a logical logpoint installed with the MMU off).
    bool has_phys_pages;
    uint32_t start_phys_page;
    uint32_t end_phys_page;

    // For PC logpoints, the install-time physical *address* range (not page —
    // a page-granular compare fires on every instruction sharing the page,
    // which made PC logpoints unusable); only meaningful when has_phys is
    // set, otherwise the logical compare is the only test.
    bool has_phys;
    uint32_t start_phys;
    uint32_t end_phys;
    // Both physical ranges are a SNAPSHOT of the MMU mapping at install time
    // and are never refreshed: if the guest later remaps the logical range to
    // different physical pages, the physical match keeps following the old
    // pages (the logical match still follows the new ones).  Re-add the
    // logpoint after a remap to watch the new physical pages.

    // Optional value filter for memory logpoints: when value_filter_active is
    // true, the hook fires only if the access value equals value_filter.
    // Useful for needle-in-haystack searches (e.g. "find the write of
    // 0x4244E607 to this page") where most accesses on a hot page are noise.
    bool value_filter_active;
    uint32_t value_filter;

    // A watchpoint: a memory logpoint that stops the machine after the
    // accessing instruction instead of logging (debug.watchpoints, #180).
    // Listed by its own collection, never by debug.logpoints.
    bool stops;
    // A disabled watchpoint is kept but ignored (the entry's `enabled`).
    bool disabled;
    // Its page refcounts are released (lp_release_pages)
    bool pages_released;

    // Sparse stable id and the per-entry object_t. Same shape as the
    // breakpoint struct above.
    int id;
    struct object *entry_object;

    logpoint_t *next;
    logpoint_t *kind_next; // next in debug->pc_logpoints or ->mem_logpoints
};

// ============================================================================
// Id-keyed list walks
// ============================================================================
//
// Every breakpoint and logpoint carries a sparse stable id (never recycled,
// max-id-ever + 1 on add), which the indexed-child callbacks expose as the
// "index" segment.  One set of walks serves both lists.  The logpoint list
// holds two collections, the logpoints and the watchpoints (`stops`), which
// share its id counter, so each walk takes a selector: DP_ANY, or the
// `stops` value of one collection.  Breakpoints ignore it.

#define DP_ANY -1

// Selectors: whether entry p belongs to the walk's collection
#define DP_BP_SELECTED(p, sel) ((void)(p), (void)(sel), true)
#define DP_LP_SELECTED(p, sel) ((sel) == DP_ANY || (p)->stops == ((sel) != 0))

// The walks over one list type:
//   NAME_by_id      the live entry with this id, or NULL;
//   NAME_next_id    the smallest live id strictly greater than prev_id (any
//                   if prev_id < 0), or -1: a linear scan, as the list is in
//                   add order, so next() yields ascending ids even after
//                   entries were removed and re-added;
//   NAME_unlink     unlink the entry with this id and return it (NULL if
//                   none), matching the id, never the list position;
//   NAME_free_where free every selected entry; returns how many.
#define DP_LIST_OPS(NAME, type_t, SELECTED)                                                                            \
    static type_t *NAME##_by_id(type_t *head, int id, int sel) {                                                       \
        for (type_t *p = head; p; p = p->next)                                                                         \
            if (p->id == id && SELECTED(p, sel))                                                                       \
                return p;                                                                                              \
        return NULL;                                                                                                   \
    }                                                                                                                  \
    static int NAME##_next_id(type_t *head, int prev_id, int sel) {                                                    \
        int best = -1;                                                                                                 \
        for (type_t *p = head; p; p = p->next)                                                                         \
            if (p->id > prev_id && SELECTED(p, sel) && (best < 0 || p->id < best))                                     \
                best = p->id;                                                                                          \
        return best;                                                                                                   \
    }                                                                                                                  \
    static type_t *NAME##_unlink(type_t **pp, int id, int sel) {                                                       \
        for (; *pp; pp = &(*pp)->next) {                                                                               \
            type_t *p = *pp;                                                                                           \
            if (p->id == id && SELECTED(p, sel)) {                                                                     \
                *pp = p->next;                                                                                         \
                return p;                                                                                              \
            }                                                                                                          \
        }                                                                                                              \
        return NULL;                                                                                                   \
    }                                                                                                                  \
    static int NAME##_free_where(type_t **pp, int sel, void (*free_fn)(type_t *)) {                                    \
        int count = 0;                                                                                                 \
        while (*pp) {                                                                                                  \
            type_t *p = *pp;                                                                                           \
            if (!SELECTED(p, sel)) {                                                                                   \
                pp = &p->next;                                                                                         \
                continue;                                                                                              \
            }                                                                                                          \
            *pp = p->next;                                                                                             \
            free_fn(p);                                                                                                \
            count++;                                                                                                   \
        }                                                                                                              \
        return count;                                                                                                  \
    }

DP_LIST_OPS(bp_list, breakpoint_t, DP_BP_SELECTED)
DP_LIST_OPS(lp_list, logpoint_t, DP_LP_SELECTED)

// ============================================================================
// Static Helpers
// ============================================================================

// Read the opcode word at addr for a disassembly line.  Returns false when
// there is no memory to read (no machine yet), so the caller can show the
// word as unreadable rather than as a plausible-looking $0000.
static bool cpu_get_uint16(uint32_t addr, uint16_t *out) {
    if (!system_memory())
        return false;
    *out = memory_debug_read_uint16(addr);
    return true;
}

// Mask selecting the low `size` bytes of a bus value.  `size` is 1, 2 or 4
// for every access the memory layer reports; anything else (0 included,
// where the shift arithmetic would produce an all-zero mask) is treated as
// a full 32-bit access rather than silently masking the value away.
static uint32_t access_width_mask(unsigned size) {
    return (size == 1) ? 0xFFu : (size == 2) ? 0xFFFFu : 0xFFFFFFFFu;
}

// Width letter for an access size, as printed after an address ($1234.w)
static char access_width_letter(unsigned size) {
    return (size == 1) ? 'b' : (size == 2) ? 'w' : 'l';
}

// Bit of debug->bp_pc_filter that a logical breakpoint at `addr` sets
static uint64_t bp_filter_bit(uint32_t addr) {
    return 1ull << ((addr >> 1) & 63); // instructions are word-aligned
}

// Rebuild the breakpoint fast-path filter after the list changed.
// Disabled entries are kept in the filter; it only has to be conservative.
static void index_breakpoints(debug_t *debug) {
    debug->bp_pc_filter = 0;
    debug->bp_any_physical = false;
    for (breakpoint_t *bp = debug->breakpoints; bp; bp = bp->next) {
        if (bp->space == ADDR_SPACE_PHYSICAL)
            debug->bp_any_physical = true;
        else
            debug->bp_pc_filter |= bp_filter_bit(bp->addr);
    }
}

// Rebuild the per-kind logpoint chains after the list changed
static void index_logpoints(debug_t *debug) {
    logpoint_t **pc_tail = &debug->pc_logpoints;
    logpoint_t **mem_tail = &debug->mem_logpoints;
    for (logpoint_t *lp = debug->logpoints; lp; lp = lp->next) {
        logpoint_t ***tail = (lp->kind == LP_KIND_PC) ? &pc_tail : &mem_tail;
        **tail = lp;
        *tail = &lp->kind_next;
    }
    *pc_tail = NULL;
    *mem_tail = NULL;
}

// Per-entry object factories for debug.breakpoints[id] / debug.logpoints[id]
// (defined with their entry classes below).
static struct object *make_breakpoint_object(breakpoint_t *bp);
static struct object *make_logpoint_object(logpoint_t *lp);

// ============================================================================
// Operations
// ============================================================================

// Add a breakpoint at addr in the given space; NULL on allocation failure
static breakpoint_t *add_breakpoint(debug_t *debug, uint32_t addr, addr_space_t space) {

    breakpoint_t *bp = calloc(1, sizeof(breakpoint_t));

    if (bp == NULL)
        return NULL;

    bp->addr = addr;
    bp->space = space;
    bp->condition = NULL;
    bp->hit_count = 0;
    bp->id = debug->next_breakpoint_id++;
    // The per-entry object exposed as debug.breakpoints[id]; object_delete
    // fires its invalidator hooks when the breakpoint is removed.
    bp->entry_object = make_breakpoint_object(bp);
    object_set_logical_parent(bp->entry_object, debug->bp_collection_object, NULL, bp->id, NULL);

    // add bp to a linked list
    bp->next = debug->breakpoints;
    debug->breakpoints = bp;
    index_breakpoints(debug);

    debug->active = true;

    return bp;
}

// Refuse a breakpoint condition that does not compile, before it is stored:
// compiling reads and calls nothing.  VK_NONE when `expr` is well-formed,
// else VK_ERROR naming the condition and what is wrong with it.
static value_t check_breakpoint_condition(const char *expr) {
    return gs_lua_condition_check(expr);
}

// Evaluate a breakpoint condition: a Lua expression in the shell spelling
// (gs_lua.h) -- `machine.cpu.d0 == 0`, `$pc >= 0x10000000 && ...`,
// `machine.memory.peek.l(0x1201D420) == 0xE000`.  Compiled once, run at each
// hit; false, nil, 0 and none are false.  One whose evaluation fails at the
// hit (a path that does not resolve there) is true, so the failure does not
// silently swallow hits.  The text is copied first: the condition may remove
// the breakpoint that owns it (debug.breakpoints.clear()).
static bool eval_breakpoint_condition(const char *expr) {
    if (!expr || !*expr)
        return true;
    char *copy = strdup(expr);
    if (!copy)
        return true;
    bool r = gs_lua_condition_eval(copy);
    free(copy);
    return r;
}

// Set a logpoint at the specified address range (end_addr == addr for single address)
static logpoint_t *set_logpoint(debug_t *debug, uint32_t addr, uint32_t end_addr, int level) {

    logpoint_t *lp = calloc(1, sizeof(logpoint_t));

    if (lp == NULL)
        return NULL;

    lp->addr = addr;
    lp->end_addr = end_addr;
    lp->space = ADDR_SPACE_LOGICAL;
    lp->kind = LP_KIND_PC;
    lp->level = level;
    lp->hit_count = 0;
    lp->message = NULL;
    // PC logpoints don't touch the memory-logpoint page refcounts (those are
    // for the memory slow-path hook), but we DO record the install-time
    // physical address range so the per-instruction check can fire when the
    // same physical instruction is executed via an aliased VA — same intent as
    // de9bde3 for memory logpoints, but address-exact: comparing pages made a
    // single-address logpoint fire on every instruction sharing its page.
    // When paging is off or translation fails, leave has_phys clear and fall
    // back to the logical match.
    if (memory_paging_on()) {
        bool is_identity, valid;
        uint32_t phys_start = debug_translate_pc(addr, &is_identity, &valid);
        if (valid) {
            uint32_t phys_end = debug_translate_pc(end_addr, &is_identity, &valid);
            if (valid) {
                lp->has_phys = true;
                lp->start_phys = phys_start;
                lp->end_phys = phys_end;
                if (lp->end_phys < lp->start_phys) {
                    uint32_t tmp = lp->start_phys;
                    lp->start_phys = lp->end_phys;
                    lp->end_phys = tmp;
                }
            }
        }
    }
    lp->value_filter_active = false;
    lp->value_filter = 0;
    lp->id = debug->next_logpoint_id++;
    lp->entry_object = make_logpoint_object(lp);
    object_set_logical_parent(lp->entry_object, debug->lp_collection_object, NULL, lp->id, NULL);

    // add lp to a linked list
    lp->next = debug->logpoints;
    debug->logpoints = lp;
    index_logpoints(debug);

    debug->active = true;

    return lp;
}

// Install a memory-access logpoint (write/read/rw).  Forces the covered pages
// through the memory slow path so the hook can observe every access.  No
// impact on the fast path for other pages.  When space == ADDR_SPACE_LOGICAL the
// current MMU mapping is also consulted and the corresponding physical pages
// are watched, so an access via an alias of the same physical page still
// fires the hook.  When space == ADDR_SPACE_PHYSICAL only the physical watch is
// installed (no logical-page watch) — the caller observes every alias.
static struct object *make_watchpoint_object(logpoint_t *lp);

// The installer behind set_memory_logpoint and the watchpoint add: `stops`
// makes the entry a watchpoint (its own entry class, the stopping hook path).
static logpoint_t *install_memory_logpoint(debug_t *debug, uint32_t addr, uint32_t end_addr, addr_space_t space,
                                           int kind, int level, bool stops) {
    // calloc, so has_phys / has_phys_pages start clear ("no physical
    // range"), matching set_logpoint.  This used to malloc and then assign
    // 14 of the 16 fields by hand, leaving the physical range as heap garbage.
    logpoint_t *lp = calloc(1, sizeof(logpoint_t));
    if (!lp)
        return NULL;
    lp->addr = addr;
    lp->end_addr = end_addr;
    lp->space = space;
    lp->kind = kind;
    lp->level = level;
    lp->hit_count = 0;
    lp->message = NULL;
    lp->value_filter_active = false;
    lp->value_filter = 0;
    lp->stops = stops;
    lp->id = debug->next_logpoint_id++;
    lp->entry_object = stops ? make_watchpoint_object(lp) : make_logpoint_object(lp);
    object_set_logical_parent(lp->entry_object, stops ? debug->wp_collection_object : debug->lp_collection_object, NULL,
                              lp->id, NULL);
    lp->next = debug->logpoints;
    debug->logpoints = lp;
    index_logpoints(debug);
    debug->active = true;

    uint32_t start_page = addr >> MEM_PAGE_SHIFT;
    uint32_t end_page = end_addr >> MEM_PAGE_SHIFT;

    if (space == ADDR_SPACE_LOGICAL) {
        memory_logpoint_install(start_page, end_page);
        // Also watch the physical pages the current MMU mapping points at —
        // catches aliases (same physical reached via different logical addrs).
        // Translate via the current CPU mode rather than hardcoded supervisor
        // so that under TC.SRE=1 (separate user/supervisor roots) a logpoint
        // installed while user code is running watches the user mapping.
        const mem_translate_if_t *xif = memory_translate_if();
        if (memory_paging_on()) {
            bool supervisor = debug_cpu_is_supervisor();
            uint32_t phys_start, phys_end; // the logical address where none is valid
            memory_translate(addr, supervisor, false, &phys_start, NULL);
            memory_translate(end_addr, supervisor, false, &phys_end, NULL);
            phys_start >>= MEM_PAGE_SHIFT;
            phys_end >>= MEM_PAGE_SHIFT;
            if (phys_end < phys_start) {
                uint32_t tmp = phys_start;
                phys_start = phys_end;
                phys_end = tmp;
            }
            memory_logpoint_install_phys(phys_start, phys_end);
            lp->has_phys_pages = true;
            lp->start_phys_page = phys_start;
            lp->end_phys_page = phys_end;
        } else if (xif && xif->translate_world) {
            // An MMU with a Macintosh-world view (the PowerPC's): watch the
            // physical pages behind the 68k-world mapping too, so aliases and
            // physical-address routes (DMA, supervisor identity) stay off the
            // fast path.  translate_world resolves the user data context
            // whatever the stop context (memory.h).
            {
                uint32_t phys_start = 0, phys_end = 0;
                bool ok_start = xif->translate_world(xif->ctx, addr, &phys_start);
                bool ok_end = xif->translate_world(xif->ctx, end_addr, &phys_end);
                phys_start >>= MEM_PAGE_SHIFT;
                phys_end >>= MEM_PAGE_SHIFT;
                if (ok_start && ok_end) {
                    if (phys_end < phys_start) {
                        uint32_t tmp = phys_start;
                        phys_start = phys_end;
                        phys_end = tmp;
                    }
                    memory_logpoint_install_phys(phys_start, phys_end);
                    lp->has_phys_pages = true;
                    lp->start_phys_page = phys_start;
                    lp->end_phys_page = phys_end;
                }
            }
        }
    } else {
        // Physical-space logpoint: only the physical array is bumped.
        memory_logpoint_install_phys(start_page, end_page);
        lp->has_phys_pages = true;
        lp->start_phys_page = start_page;
        lp->end_phys_page = end_page;
    }
    return lp;
}

// Install a memory logpoint (write/read/rw) that logs rather than stops
static logpoint_t *set_memory_logpoint(debug_t *debug, uint32_t addr, uint32_t end_addr, addr_space_t space, int kind,
                                       int level) {
    return install_memory_logpoint(debug, addr, end_addr, space, kind, level, false);
}

// Render a logpoint's `message=` template: the shell spelling (`$value`,
// `${machine.cpu.pc}`, `${value:08x}`) compiled to a Lua template the first
// time it fires and cached by its text (gs.shell_template), so a hot
// logpoint pays one call per fire, not a parse.
static void format_logpoint_message(char *buf, size_t buf_size, const char *msg, uint32_t addr, uint32_t value,
                                    unsigned size) {
    if (!msg) {
        buf[0] = '\0';
        return;
    }
    // The three event-intrinsic values live nowhere else -- there is no
    // object holding "the byte that just got written to 0x4000" -- so they
    // are per-fire bindings ahead of the globals.  The value is masked to
    // its width so 1/2-byte writes don't read as full 32-bit words.
    static const char *const names[] = {"value", "addr", "size"};
    value_t vals[3] = {
        val_uint(4, value & access_width_mask(size)),
        val_uint(4, addr),
        val_uint(1, size),
    };
    // A private copy: the template may remove the logpoint that owns `msg`
    // (${debug.logpoints.clear()}).
    char *copy = strdup(msg);
    if (!copy) {
        buf[0] = '\0';
        return;
    }
    value_t v = gs_lua_expand(copy, 3, names, vals);
    free(copy);
    const char *s = (v.kind == VK_STRING && v.s) ? v.s : (v.kind == VK_ERROR && v.err) ? v.err : "";
    size_t n = strlen(s);
    if (n >= buf_size)
        n = buf_size - 1;
    memcpy(buf, s, n);
    buf[n] = '\0';
    value_free(&v);
}

// ============================================================================
// Logpoints as log sources
// ============================================================================

// A logpoint's records come from its entry (machine.debug.logpoints[n], class
// `logpoint`), whose gate each logpoint's own level is compared against; the
// screen's (frames) from machine.screen.  A logpoint is itself the request to
// record, so its gate passes every level until log.set lowers it.
LOG_GATE(logpoint, .level = LOG_LEVEL_ALL, .default_level = LOG_LEVEL_ALL);
LOG_GATE(screen);

// The access that fired a logpoint
enum { LP_ACCESS_EXEC = 0, LP_ACCESS_READ, LP_ACCESS_WRITE, LP_ACCESS_RETURN };
static const char *const lp_access_names[] = {"exec", "read", "write", "return", NULL};

// The intrinsic fields every logpoint record carries, before the user's
#define LP_INTRINSIC 5

// True when this hit makes a record: one compare against the gate, then the
// sample= count
static bool lp_record_on(logpoint_t *lp) {
    if (!lp->event || lp->level > log_gate_logpoint.level)
        return false;
    if (lp->sample > 1 && (lp->hit_count % lp->sample) != 1)
        return false;
    return true;
}

// The function's return address at a pc logpoint's hit: on 68K the long at
// (A7) on entry, on PowerPC the link register
static uint32_t lp_return_address(void) {
    config_t *running = system_running();
    if (running && running->ppc)
        return ppc_get_lr(running->ppc);
    if (running && running->cpu)
        return memory_debug_read_uint32(cpu_get_an(running->cpu, 7));
    return 0;
}

// Builds the logpoint's event declaration: the intrinsic fields, then
// message, then the user's; its kind and value field from kind= / field=
static bool lp_build_event(logpoint_t *lp) {
    log_event_t *ev = calloc(1, sizeof *ev);
    if (!ev)
        return false;
    ev->gate = &log_gate_logpoint;
    ev->name = lp->name ? lp->name : "logpoint";
    ev->level = lp->level;
    ev->kind = (uint8_t)(lp->call ? LOG_BEGIN : lp->ev_kind);
    ev->value = lp->value_field;
    ev->site = (log_site_t){__FILE__, __LINE__, NULL, 0, 0};
    int n = 0;
    ev->fields[n++] = (log_field_t){.name = "access", .type = LOG_FT_ENUM, .width = 4, .names = lp_access_names};
    ev->fields[n++] = (log_field_t){.name = "addr", .type = LOG_FT_U32, .width = 4, .flags = LOG_FF_HEX};
    ev->fields[n++] = (log_field_t){.name = "value", .type = LOG_FT_U32, .width = 4, .flags = LOG_FF_HEX};
    ev->fields[n++] = (log_field_t){.name = "size", .type = LOG_FT_U32, .width = 1};
    ev->fields[n++] = (log_field_t){.name = "pc", .type = LOG_FT_U32, .width = 4, .flags = LOG_FF_HEX};
    ev->fields[n++] = (log_field_t){.name = "message", .type = LOG_FT_STR};
    for (int i = 0; i < lp->n_user && n < LOG_EVENT_MAX_FIELDS; i++)
        ev->fields[n++] = (log_field_t){.name = lp->user_names[i], .type = LOG_FT_STR};
    ev->nfields = (uint8_t)n;
    // The text: the message when there is one, else the access; then the
    // user fields as key=value
    char tmpl[512];
    size_t o = 0;
    if (lp->message)
        o += (size_t)snprintf(tmpl + o, sizeof tmpl - o, "{message}");
    else if (lp->kind == LP_KIND_PC)
        o += (size_t)snprintf(tmpl + o, sizeof tmpl - o, "{access} {addr}");
    else
        o += (size_t)snprintf(tmpl + o, sizeof tmpl - o, "{access} {addr}.{size} value={value} pc={pc}");
    for (int i = 0; i < lp->n_user && o < sizeof tmpl; i++)
        o += (size_t)snprintf(tmpl + o, sizeof tmpl - o, " %s={%s}", lp->user_names[i], lp->user_names[i]);
    ev->tmpl = strdup(tmpl);
    ev->site.fmt = ev->tmpl;
    lp->event = ev;
    log_event_register(ev);
    if (lp->call) {
        // The return: the same fields, as the span's end
        log_event_t *end = malloc(sizeof *end);
        if (!end)
            return false;
        *end = *ev;
        end->next = NULL;
        end->kind = LOG_END;
        end->tmpl = strdup("return {addr}");
        end->site = (log_site_t){__FILE__, __LINE__, end->tmpl, 0, 0};
        lp->end_event = end;
        log_event_register(end);
    }
    return ev->tmpl != NULL;
}

// Frees the logpoint's event and its declaration strings
static void lp_free_event(logpoint_t *lp) {
    if (lp->event) {
        log_event_unregister(lp->event);
        free((char *)lp->event->tmpl);
        free(lp->event);
        lp->event = NULL;
    }
    if (lp->end_event) {
        log_event_unregister(lp->end_event);
        free((char *)lp->end_event->tmpl);
        free(lp->end_event);
        lp->end_event = NULL;
    }
    free(lp->name);
    free(lp->value_field);
    for (int i = 0; i < lp->n_user; i++) {
        free(lp->user_names[i]);
        free(lp->user_tmpls[i]);
    }
    lp->n_user = 0;
}

static void format_logpoint_message(char *buf, size_t buf_size, const char *msg, uint32_t addr, uint32_t value,
                                    unsigned size);
static void free_logpoint_now(logpoint_t *lp);

// Logpoint hits being handled (nesting depth), and the logpoints deleted
// meanwhile.  Process-wide rather than in debug_t on purpose: a hit can tear
// its own machine (and debug_t) down, and the queue must outlive that; the
// machine-specific part of a free (the page refcounts) is done at teardown
// instead (debug_cleanup).  A hit's templates run Lua, which may delete logpoints --
// the one firing included (machine.debug.logpoints.clear() in a message) --
// while the hit still uses its event, entry object and list links; those
// are freed once the outermost hit is done.
static int s_lp_hold;
static logpoint_t *s_lp_deferred;

// Begins handling logpoint hits: deletions are deferred until lp_release
static void lp_hold(void) {
    s_lp_hold++;
}

// Ends handling logpoint hits; the outermost frees what was deleted meanwhile
static void lp_release(void) {
    if (--s_lp_hold > 0)
        return;
    while (s_lp_deferred) {
        logpoint_t *lp = s_lp_deferred;
        s_lp_deferred = lp->next;
        free_logpoint_now(lp);
    }
}

// Emits one record of the logpoint: the intrinsic fields, the message and
// the user fields expanded now.  `span`/`parent` as log_event_emitv; returns
// the span of a call's begin.  The templates may edit the logpoint list, so
// everything is copied out of `lp` first.
static uint32_t lp_emit(logpoint_t *lp, int access, uint32_t addr, uint32_t value, unsigned size, uint32_t span) {
    lp_hold(); // the templates may delete lp: its event and object outlive this record
    log_event_t *ev = access == LP_ACCESS_RETURN ? lp->end_event : lp->event;
    struct object *src = lp->entry_object;
    int level = lp->level;
    int n_user = lp->n_user;
    // A call's return evaluates nothing: its begin carries the message and
    // the fields, which read the arguments at the call (at the return they
    // would read whatever the stack holds then)
    bool ret = access == LP_ACCESS_RETURN;
    char *msg = lp->message && !ret ? strdup(lp->message) : NULL;
    char *tmpls[LP_USER_FIELDS_MAX] = {0};
    for (int i = 0; i < n_user && !ret; i++)
        tmpls[i] = strdup(lp->user_tmpls[i]);
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    uint32_t pc = dif ? dif->get_pc(dif->ctx) : 0;

    log_fval_t vals[LOG_EVENT_MAX_FIELDS];
    memset(vals, 0, sizeof vals);
    vals[0].u = (uint64_t)access;
    vals[1].u = addr;
    vals[2].u = value & access_width_mask(size ? size : 4);
    vals[3].u = size;
    vals[4].u = pc;
    char texts[1 + LP_USER_FIELDS_MAX][256];
    texts[0][0] = '\0';
    if (msg)
        format_logpoint_message(texts[0], sizeof texts[0], msg, addr, value, size);
    vals[LP_INTRINSIC].s = texts[0];
    vals[LP_INTRINSIC].len = strlen(texts[0]);
    for (int i = 0; i < n_user; i++) {
        texts[1 + i][0] = '\0';
        if (tmpls[i])
            format_logpoint_message(texts[1 + i], sizeof texts[1 + i], tmpls[i], addr, value, size);
        vals[LP_INTRINSIC + 1 + i].s = texts[1 + i];
        vals[LP_INTRINSIC + 1 + i].len = strlen(texts[1 + i]);
    }
    uint32_t out = 0;
    if (!ev)
        ;
    else if (access == LP_ACCESS_RETURN)
        log_event_emitv(ev, src, span, 0, level, vals); // the call's end
    else
        out = log_event_emitv(ev, src, 0, 0, level, vals);
    free(msg);
    for (int i = 0; i < n_user; i++)
        free(tmpls[i]);
    lp_release();
    return out;
}

// Ends the call spans whose function returned to `pc`
static void lp_check_returns(debug_t *debug, uint32_t pc) {
    int pending = 0;
    lp_hold(); // the walk survives a template deleting logpoints
    for (logpoint_t *lp = debug->pc_logpoints; lp; lp = lp->kind_next) {
        for (int i = lp->n_calls - 1; i >= 0; i--) {
            if (lp->calls[i].ret != pc)
                continue;
            uint32_t span = lp->calls[i].span;
            // Drop this call and any deeper one that never returned here
            lp->n_calls = i;
            if (lp->event && lp->level <= log_gate_logpoint.level) {
                int id = lp->id;
                lp_emit(lp, LP_ACCESS_RETURN, pc, 0, 0, span);
                // The templates may edit the list: recount from the start
                if (!lp_list_by_id(debug->logpoints, id, DP_ANY)) {
                    lp_release();
                    pending = 0;
                    for (logpoint_t *q = debug->pc_logpoints; q; q = q->kind_next)
                        pending += q->n_calls;
                    debug->lp_calls_pending = pending;
                    return;
                }
            }
            break;
        }
        pending += lp->n_calls;
    }
    debug->lp_calls_pending = pending;
    lp_release();
}

// ============================================================================
// Exception trace ring
// ============================================================================

// The exception events (log.h): one per CPU class, so a record is the CPU's
// and `log.set class=m68030 level=3` turns them on.  A 68K `exception` names
// its vector (the A-trap's name for a line-1010 exception); a bus or address
// error is a `fault`, whose frame also records the format, the access and
// the fault address.  The PowerPC's carries its SRR0, DAR and MSR.
#define EXC_68K_EVENT(var, fvar, gate)                                                                                 \
    LOG_EVENT_EX(var, gate, 3, "exception", LOG_INSTANT,                                                               \
                 (.doc = "An exception or interrupt taken: its vector and name (an A-trap's name for line 1010)"),     \
                 "vec={vector} {name} pc={pc} saved_pc={saved_pc} sr={sr} vbr={vbr}", F_X16(vector), F_STR(name),      \
                 F_X32(pc), F_X32(saved_pc), F_X16(sr), F_X32(vbr), F_BOOL(double_fault))                              \
    LOG_EVENT_EX(fvar, gate, 3, "fault", LOG_INSTANT,                                                                  \
                 (.doc = "A bus or address error: the exception, with the frame format and the access that faulted"),  \
                 "vec={vector} {name} fmt={fmt} rw={rw} addr={addr} pc={pc} saved_pc={saved_pc} sr={sr} vbr={vbr}",    \
                 F_X16(vector), F_STR(name), F_X8(fmt), F_STR(rw), F_X32(addr), F_X32(pc), F_X32(saved_pc), F_X16(sr), \
                 F_X32(vbr), F_BOOL(double_fault))
EXC_68K_EVENT(exc_ev_68000, fault_ev_68000, m68000)
EXC_68K_EVENT(exc_ev_68020, fault_ev_68020, m68020)
EXC_68K_EVENT(exc_ev_68030, fault_ev_68030, m68030)
EXC_68K_EVENT(exc_ev_68040, fault_ev_68040, m68040)
// The interrupt level the CPU sees, as a state: 0-7 on a 68K, the external
// interrupt line (0 or 1) on a PowerPC
#define IRQ_EVENT(var, gate)                                                                                           \
    LOG_EVENT_EX(var, gate, 3, "irq", LOG_STATE,                                                                       \
                 (.value = "level", .doc = "The interrupt level the CPU sees changed"), "irq {level}", F_U8(level))
IRQ_EVENT(irq_ev_68000, m68000)
IRQ_EVENT(irq_ev_68020, m68020)
IRQ_EVENT(irq_ev_68030, m68030)
IRQ_EVENT(irq_ev_68040, m68040)
IRQ_EVENT(irq_ev_ppc, ppc_cpu)
LOG_EVENT(exc_ev_ppc, ppc_cpu, 3, "exception", LOG_INSTANT, "vec={vector} dar={dar} pc={pc} srr0={srr0} msr={msr}",
          F_X32(vector), F_X32(dar), F_X32(pc), F_X32(srr0), F_X32(msr));

// Forget the cached CPU object (its invalidator: the object is going away)
static void exc_cpu_forget(void *ud) {
    ((debug_t *)ud)->exc_cpu = NULL;
}

// The running machine's CPU object.  Resolved once per debugger and kept
// until the object is deleted: the exception events ask for it on every
// exception, which with A-traps is tens of thousands of times a second.
static struct object *exc_cpu_object(void) {
    debug_t *debug = system_debug();
    if (debug && debug->exc_cpu)
        return debug->exc_cpu;
    node_t n = object_resolve(object_root(), "machine.cpu");
    struct object *cpu = node_valid(n) && !n.member ? n.obj : NULL;
    if (debug && cpu) {
        debug->exc_cpu = cpu;
        object_register_invalidator(cpu, exc_cpu_forget, debug);
    }
    return cpu;
}

// The 68K exception event of the running CPU's class, its fault event when
// `fault` (NULL: none matches)
static log_event_t *exc_event_68k(struct object *cpu, bool fault) {
    const class_desc_t *c = cpu ? object_class(cpu) : NULL;
    log_event_t *evs[] = {&exc_ev_68000, &exc_ev_68020, &exc_ev_68030, &exc_ev_68040};
    log_event_t *faults[] = {&fault_ev_68000, &fault_ev_68020, &fault_ev_68030, &fault_ev_68040};
    for (int i = 0; c && i < 4; i++)
        if (strcmp(log_gate_class(evs[i]->gate), c->name) == 0)
            return fault ? faults[i] : evs[i];
    return NULL;
}

// The name of 68K exception vector `vector` (its offset in the table), in
// `buf` when it needs composing
static const char *exc_68k_vector_name(uint32_t vector, char *buf, size_t cap) {
    static const char *const fixed[] = {
        [0x08 / 4] = "Bus error",
        [0x0C / 4] = "Address error",
        [0x10 / 4] = "Illegal instruction",
        [0x14 / 4] = "Zero divide",
        [0x18 / 4] = "CHK",
        [0x1C / 4] = "TRAPV",
        [0x20 / 4] = "Privilege violation",
        [0x24 / 4] = "Trace",
        [0x28 / 4] = "Line 1010",
        [0x2C / 4] = "Line 1111",
        [0x34 / 4] = "Coprocessor protocol violation",
        [0x38 / 4] = "Format error",
        [0x3C / 4] = "Uninitialized interrupt",
        [0x60 / 4] = "Spurious interrupt",
        [0xC0 / 4] = "FP branch on unordered",
        [0xC4 / 4] = "FP inexact result",
        [0xC8 / 4] = "FP divide by zero",
        [0xCC / 4] = "FP underflow",
        [0xD0 / 4] = "FP operand error",
        [0xD4 / 4] = "FP overflow",
        [0xD8 / 4] = "FP signaling NaN",
        [0xDC / 4] = "FP unimplemented data type",
        [0xE0 / 4] = "MMU configuration error",
        [0xE4 / 4] = "MMU illegal operation",
        [0xE8 / 4] = "MMU access level violation",
    };
    if (vector >= 0x64 && vector <= 0x7C) {
        snprintf(buf, cap, "Level %u autovector", (unsigned)((vector - 0x60) / 4));
        return buf;
    }
    if (vector >= 0x80 && vector <= 0xBC) {
        snprintf(buf, cap, "TRAP #%u", (unsigned)((vector - 0x80) / 4));
        return buf;
    }
    if (vector >= 0x100) {
        snprintf(buf, cap, "User interrupt %u", (unsigned)(vector / 4));
        return buf;
    }
    if (vector / 4 < sizeof fixed / sizeof fixed[0] && fixed[vector / 4])
        return fixed[vector / 4];
    snprintf(buf, cap, "Vector %u", (unsigned)(vector / 4));
    return buf;
}

// True when any 68K exception event is on (one compare each)
static inline bool exc_68k_on(void) {
    return log_event_on(&exc_ev_68000) || log_event_on(&exc_ev_68020) || log_event_on(&exc_ev_68030) ||
           log_event_on(&exc_ev_68040);
}

// Write one ring entry; the fields are in the 68K roles (debug.h,
// exc_trace_arch, says which a PowerPC entry reuses).
static void exc_trace_push(uint8_t arch, uint32_t vector, uint32_t faulting_pc, uint32_t saved_pc, uint32_t fault_addr,
                           uint32_t rw, uint32_t vbr, uint16_t sr, uint16_t format_frame, int double_fault_kind) {
    // The ring of the machine the exception happened on (none while no
    // debugger exists, e.g. mid-build)
    debug_t *debug = system_debug();
    if (!debug)
        return;
    uint32_t idx = debug->exc_head % EXC_TRACE_RING_SIZE;
    exc_trace_entry_t *e = &debug->exc_ring[idx];
    e->ts = cpu_instr_count();
    e->faulting_pc = faulting_pc;
    e->saved_pc = saved_pc;
    e->fault_addr = fault_addr;
    e->vbr = vbr;
    e->vector = vector;
    e->sr = sr;
    e->format_frame = format_frame;
    e->rw = (uint8_t)rw;
    e->double_fault_kind = (uint8_t)double_fault_kind;
    e->arch = arch;
    debug->exc_head = (debug->exc_head + 1) % EXC_TRACE_RING_SIZE;
    debug->exc_count++;
}

void exc_trace_record(uint32_t vector, uint32_t faulting_pc, uint32_t saved_pc, uint32_t fault_addr, uint32_t rw,
                      uint32_t vbr, uint16_t sr, uint16_t format_frame, int double_fault_kind) {
    exc_trace_push(EXC_ARCH_M68K, vector, faulting_pc, saved_pc, fault_addr, rw, vbr, sr, format_frame,
                   double_fault_kind);
    // A record of the CPU's exception event, when its class's gate is on:
    // four compares when every gate is off.
    if (!exc_68k_on())
        return;
    struct object *cpu = exc_cpu_object();
    // Bus error ($008) and address error ($00C) frames carry the access
    bool fault = vector == 0x008 || vector == 0x00C;
    log_event_t *ev = exc_event_68k(cpu, fault);
    if (!ev || !log_event_on(ev))
        return;
    // Line 1010 ($028) is the OS call interface, so decode the trap word at the
    // faulting PC: the stream then reads as a Toolbox/OS call trace instead of
    // a wall of identical vector numbers.
    char name_buf[32];
    const char *name = NULL;
    if (vector == 0x028 && debug_mac_naming_active())
        name = debug_mac_atrap_name(memory_debug_read_uint16(faulting_pc), name_buf, sizeof(name_buf));
    if (!name || !*name)
        name = exc_68k_vector_name(vector, name_buf, sizeof(name_buf));
    if (fault)
        log_event_emit(ev, cpu, 0, 0, (unsigned)vector, name, (unsigned)format_frame, rw ? "R" : "W",
                       (unsigned)fault_addr, (unsigned)faulting_pc, (unsigned)saved_pc, (unsigned)sr, (unsigned)vbr,
                       double_fault_kind != 0);
    else
        log_event_emit(ev, cpu, 0, 0, (unsigned)vector, name, (unsigned)faulting_pc, (unsigned)saved_pc, (unsigned)sr,
                       (unsigned)vbr, double_fault_kind != 0);
}

void debug_irq_level(uint32_t level) {
    if (!(log_event_on(&irq_ev_68000) || log_event_on(&irq_ev_68020) || log_event_on(&irq_ev_68030) ||
          log_event_on(&irq_ev_68040)))
        return;
    struct object *cpu = exc_cpu_object();
    const class_desc_t *c = cpu ? object_class(cpu) : NULL;
    log_event_t *evs[] = {&irq_ev_68000, &irq_ev_68020, &irq_ev_68030, &irq_ev_68040};
    for (int i = 0; c && i < 4; i++)
        if (strcmp(log_gate_class(evs[i]->gate), c->name) == 0) {
            log_event(evs[i], cpu, (unsigned)level);
            return;
        }
}

void debug_irq_level_ppc(struct object *cpu, uint32_t level) {
    log_event(&irq_ev_ppc, cpu, (unsigned)level);
}

// The PowerPC exception entry: MSR goes in the vbr slot, DAR in fault_addr
// and the vector offset in format_frame, and the entry dumps in PPC form.
// SRR0 is the resume address by construction (ppc_exception), so it fills
// both PC slots.
void exc_trace_record_ppc(uint32_t vector, uint32_t resume_pc, uint32_t dar, uint32_t msr) {
    exc_trace_push(EXC_ARCH_PPC, vector, resume_pc, resume_pc, dar, 0, msr, 0, (uint16_t)vector, 0);
    if (log_event_on(&exc_ev_ppc))
        log_event_emit(&exc_ev_ppc, exc_cpu_object(), 0, 0, (unsigned)vector, (unsigned)dar, (unsigned)resume_pc,
                       (unsigned)resume_pc, (unsigned)msr);
}

// Dump the exception trace ring buffer (most recent EXC_TRACE_RING_SIZE entries)
// to stdout, oldest first.  Filters routine vectors when filter is non-zero:
//   filter=0: print everything in ring
//   filter=1: skip TRAP #0..15 ($080-$0BC), Line 1010 ($028), Line 1111 ($02C)
//             and interrupt autovectors ($060-$07C)
void debug_exc_trace_dump(int filter) {
    debug_t *debug = system_debug();
    // 64-bit: hours of A-traps pass 2^32, and a truncated count would pick
    // the wrong start index below
    uint64_t total = debug ? debug->exc_count : 0;
    uint32_t count = total < EXC_TRACE_RING_SIZE ? (uint32_t)total : EXC_TRACE_RING_SIZE;
    out_printf("=== Exception trace ring (%llu total events, showing %u%s) ===\n", (unsigned long long)total, count,
               filter ? ", routine traps/IRQs filtered" : "");
    if (count == 0) {
        out_printf("(empty)\n");
        return;
    }
    // Walk from oldest to newest. With exc_count <= ring size, oldest is at idx 0.
    // Otherwise oldest is at exc_head, the next-write slot (= oldest live).
    uint32_t start_idx = (total <= EXC_TRACE_RING_SIZE) ? 0 : (debug->exc_head % EXC_TRACE_RING_SIZE);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = (start_idx + i) % EXC_TRACE_RING_SIZE;
        exc_trace_entry_t *e = &debug->exc_ring[idx];
        if (filter) {
            // Filter routine: TRAP #N ($080-$0BC), Line 1010/1111 ($028, $02C),
            // interrupt autovectors ($060-$07C), trace ($024)
            if ((e->vector >= 0x080 && e->vector <= 0x0BC) || e->vector == 0x028 || e->vector == 0x02C ||
                e->vector == 0x024 || (e->vector >= 0x060 && e->vector <= 0x07C))
                continue;
        }
        // Per-arch line format (the PowerPC field roles: debug.h,
        // exc_trace_arch)
        if (e->arch == EXC_ARCH_PPC) {
            out_printf("[%llu] vec=$%05X rw=%s dar=$%08X pc=$%08X srr0=$%08X msr=$%08X%s\n", (unsigned long long)e->ts,
                       e->format_frame, e->rw ? "R" : "W", e->fault_addr, e->faulting_pc, e->saved_pc, e->vbr,
                       e->double_fault_kind ? "  [DOUBLE FAULT]" : "");
        } else {
            out_printf("[%llu] vec=$%03X fmt=$%X rw=%s addr=$%08X pc=$%08X saved_pc=$%08X sr=$%04X vbr=$%08X%s\n",
                       (unsigned long long)e->ts, e->vector, e->format_frame, e->rw ? "R" : "W", e->fault_addr,
                       e->faulting_pc, e->saved_pc, e->sr, e->vbr, e->double_fault_kind ? "  [DOUBLE FAULT]" : "");
        }
    }
}

// True when the memory access the logpoint hook is servicing runs with
// supervisor privileges.  The hook runs inside the access (on the memory
// slow path), and the 68K core repoints g_active_read / g_active_write at
// the supervisor or user SoA tables on every S-bit change (cpu_internal.h),
// always as a pair, so the active write table identifies the privilege of
// the access in flight -- for reads as well as writes.  This answers from
// the memory layer's own view of the access instead of re-reading CPU state
// through the debug interface (debug_cpu_is_supervisor) from inside it.
static bool current_access_is_supervisor(void) {
    return g_active_write == g_supervisor_write;
}

// True when memory logpoints and watchpoints can run inside full-length
// sprints.  The 68K cores (switch and predecoded) materialise the PC before
// every instruction that can reach memory, so the hook's `pc` is the same in
// a long sprint as in a single step, and a watchpoint ends the sprint after
// the accessing instruction itself (debug_memory_logpoint_hook).  The
// PowerPC JIT gives no such guarantee, so PowerPC machines keep stepping.
static bool mem_hook_runs_free(void) {
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    return dif && dif->arch && strcmp(dif->arch, "m68k") == 0;
}

// Hook invoked from the memory slow path for every access on a logpoint page.
// Walks the memory-logpoint chain and emits a log line for each one that
// matches this access.  Cost is O(num memory logpoints) per access on logged
// pages only — unrelated accesses take the fast path and never reach here.
static void debug_memory_logpoint_hook(uint32_t addr, unsigned size, uint32_t value, bool is_write) {
    debug_t *debug = system_debug();
    if (!debug)
        return;
    uint32_t phys_addr = addr;
    bool phys_computed = false;
    bool phys_valid = true; // false: the access has no physical address to compare (a Lisa I/O or ROM access)
    for (logpoint_t *lp = debug->mem_logpoints; lp; lp = lp->kind_next) {
        if (lp->disabled)
            continue;
        bool match_kind = (lp->kind == LP_KIND_RW) || (is_write && lp->kind == LP_KIND_WRITE) ||
                          (!is_write && lp->kind == LP_KIND_READ);
        if (!match_kind)
            continue;
        // Check the access against the logpoint's address range — using the
        // physical address for P:-space logpoints, logical for L:-space.
        uint32_t cmp_addr;
        if (lp->space == ADDR_SPACE_PHYSICAL) {
            if (!phys_computed) {
                bool supervisor = current_access_is_supervisor();
                const mem_translate_if_t *xif = memory_translate_if();
                if (xif && xif->bus) {
                    // An MMU that owns the bus (the Lisa's): main memory's
                    // physical address; its other spaces have none (lisa_mmu.c,
                    // lisa_logpoint_notify).
                    const char *space = NULL;
                    phys_valid = memory_translate(addr, supervisor, false, &phys_addr, &space) && !space;
                } else if (memory_paging_on()) {
                    memory_translate(addr, supervisor, false, &phys_addr, NULL); // the logical address where none
                } else if (g_mem_logical_xlate && g_mem_logpoint_page_count &&
                           g_mem_logpoint_page_count[addr >> MEM_PAGE_SHIFT]) {
                    // PPC keep-logical route: a logically-watched page
                    // arrives with its logical address — translate it for
                    // the physical compare.  Unwatched pages arrive
                    // already-physical and compare as-is.
                    bool ok;
                    uint32_t pa = g_mem_logical_xlate(g_mem_logical_xlate_ctx, addr, &ok);
                    if (ok)
                        phys_addr = pa;
                }
                phys_computed = true;
            }
            if (!phys_valid)
                continue;
            cmp_addr = phys_addr;
        } else {
            cmp_addr = addr;
        }
        uint32_t a_end = cmp_addr + size - 1;
        if (a_end < lp->addr || cmp_addr > lp->end_addr)
            continue;
        // Optional value filter: skip non-matching values silently.  The
        // compare uses the size-truncated value to match the bus access width
        // (e.g. .b filter on 0x42 fires on byte writes of 0x42, but a 4-byte
        // write of 0x4244E607 has byte-extracted view that we don't compute
        // here — match the full transaction width instead).
        if (lp->value_filter_active) {
            uint32_t mask = access_width_mask(size);
            if ((value & mask) != (lp->value_filter & mask))
                continue;
        }
        lp->hit_count++;
        if (lp->stops) {
            // A watchpoint: report the access and stop the machine once the
            // instruction completes (debug_break_and_trace).  The first hit
            // inside one instruction is the one reported.
            if (!debug->watch_hit) {
                const cpu_debug_if_t *dif = system_cpu_debug_if();
                uint32_t pc = dif ? dif->get_pc(dif->ctx) : 0;
                out_printf("watchpoint #%d hit: %s $%08X.%c value=$%0*X pc=$%08X\n", lp->id,
                           is_write ? "WRITE" : "READ", addr, access_width_letter(size), (int)(size * 2), value, pc);
                debug->watch_hit = true;
                // End the sprint once this instruction completes, so the
                // scheduler stops there even when it is not single-stepping
                // (a 68K core counts the instruction off at its fetch)
                if (mem_hook_runs_free())
                    memory_end_sprint(g_sprint_io.burndown);
            }
            continue;
        }
        // The record: one compare against the logpoint gate, then the
        // sample count, then the templates
        if (!lp_record_on(lp))
            continue;
        int id = lp->id;
        lp_emit(lp, is_write ? LP_ACCESS_WRITE : LP_ACCESS_READ, addr, value, size, 0);
        // The templates may edit the logpoint list: re-find this entry
        lp = lp_list_by_id(debug->logpoints, id, DP_ANY);
        if (!lp)
            return;
    }
}

// Forward declarations for trace functions
static void trace_add_pc_entry(debug_t *debug, uint32_t pc);

// Disassemble one instruction at pc through the main-CPU debug interface,
// splitting the core's "mnemonic\toperands" text.  Returns bytes consumed
// (so callers advance the address arch-neutrally); 2 as a safe fallback
// when no machine/core is up.
// Split one disassembled instruction (the cpu_debug_if_t `disasm` text) into
// a row's mnemonic and operands: at the tab, or -- for an algebraic
// syntax with no mnemonic column, like the DSP3210's -- all of it as the
// mnemonic.  An empty text is an illegal encoding.
static void split_disasm(const char *buf, char *mnem, size_t mnem_len, char *ops, size_t ops_len) {
    if (!buf[0]) {
        snprintf(mnem, mnem_len, "ILLEGAL");
        ops[0] = '\0';
        return;
    }
    const char *tab = strchr(buf, '\t');
    if (!tab) {
        snprintf(mnem, mnem_len, "%s", buf);
        ops[0] = '\0';
        return;
    }
    snprintf(mnem, mnem_len, "%.*s", (int)(tab - buf), buf);
    snprintf(ops, ops_len, "%s", tab + 1);
}

// The split text's buffers: the longest mnemonic the 68K decoder produces is
// a 32-character trap name (_CaseAndMarkSensitiveEqualString, measured over
// every opcode), which a 31-character cap used to truncate.
#define DISASM_MNEMONIC_MAX 48
#define DISASM_OPERANDS_MAX 80

static int disasm_at(uint32_t pc, char mnemonic[DISASM_MNEMONIC_MAX], char operands[DISASM_OPERANDS_MAX]) {
    char buf[100] = "";
    int n = 2;
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    if (dif)
        n = dif->disasm(dif->ctx, pc, buf, sizeof(buf));
    split_disasm(buf, mnemonic, DISASM_MNEMONIC_MAX, operands, DISASM_OPERANDS_MAX);
    return n;
}

// Disassemble instruction at addr, write to buf, return instruction length in bytes
int debugger_disasm(char *buf, size_t buf_size, uint32_t addr) {
    char mnemonic[DISASM_MNEMONIC_MAX], operands[DISASM_OPERANDS_MAX];

    int n = disasm_at(addr, mnemonic, operands);

    // Format with address prefix.  Use snprintf to bound output: addr_str is
    // up to 39 chars, mnemonic up to 47, operands up to 79 — worst case
    // ~160 bytes, larger than the 100-byte caller buffers historically used.
    // dc19792 enlarged the inner operands buffer but missed callers; this
    // bounds the final write so a complex full-extension-word instruction
    // can't overflow.
    // The mnemonic is padded to a 9-column field and then always followed by
    // a space, so a longer one (trap names run to 32 characters) pushes the
    // operands right instead of running into them.
    char addr_str[40];
    format_address_pair(addr_str, sizeof(addr_str), addr);
    char word_str[5] = "????"; // opcode word, or ???? when unreadable
    uint16_t word;
    if (cpu_get_uint16(addr, &word))
        snprintf(word_str, sizeof(word_str), "%04x", word);
    if (buf_size > 0 && operands[0])
        snprintf(buf, buf_size, "%s  %s  %-9s %s", addr_str, word_str, mnemonic, operands);
    else if (buf_size > 0)
        snprintf(buf, buf_size, "%s  %s  %s", addr_str, word_str, mnemonic);

    return n;
}

// Disassemble instruction at current PC, write to buf (bounded by buf_size)
void debugger_disasm_pc(char *buf, size_t buf_size) {
    if (!buf || buf_size == 0)
        return;
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    if (!dif) {
        buf[0] = '\0';
        return;
    }
    debugger_disasm(buf, buf_size, dif->get_pc(dif->ctx));
}

// True when the instruction at `pc` cannot even be fetched under an MMU that
// owns the bus (the Lisa's): its segment is not present (or out of limit) in
// the context the CPU uses now, so the fetch takes a bus error and the
// operating system loads the segment and returns to `pc` -- where the
// instruction then really executes.  A breakpoint there means the latter.
// (The Lisa's MMU makes no instruction/data distinction, so its debug
// translation is exact for a fetch; the other MMU kinds keep their
// behaviour.)
static bool pc_fetch_faults(uint32_t pc) {
    const mem_translate_if_t *xif = memory_translate_if();
    if (!xif || !xif->bus)
        return false;
    uint32_t phys;
    return !memory_translate(pc, debug_cpu_is_supervisor(), true, &phys, NULL);
}

// Check the breakpoints at current_pc, the instruction about to execute.
// A hit prints, counts, and arms the resume skip; returns true on a hit.
static bool check_breakpoints(debug_t *debug, uint32_t current_pc) {
    // An instruction whose fetch faults is not about to execute: no
    // breakpoint is hit there, nor its condition evaluated or counted.
    if (pc_fetch_faults(current_pc))
        return false;
    breakpoint_t *bp = debug->breakpoints;
    while (bp != NULL) {
        // A disabled breakpoint is kept but ignored.
        if (bp->disabled) {
            bp = bp->next;
            continue;
        }
        bool hit = false;
        if (bp->space == ADDR_SPACE_LOGICAL) {
            // Logical breakpoint: compare directly with PC
            hit = (bp->addr == current_pc);
        } else {
            // Physical breakpoint: translate PC to physical and compare
            bool is_identity, valid;
            uint32_t phys_pc = debug_translate_pc(current_pc, &is_identity, &valid);
            hit = valid && (bp->addr == phys_pc);
        }
        if (hit) {
            // Evaluate optional condition — skip the break if false.
            // The condition may edit the breakpoint list, so re-find
            // this entry by id afterwards; gone means no break.
            if (bp->condition) {
                int id = bp->id;
                bool pass = eval_breakpoint_condition(bp->condition);
                bp = bp_list_by_id(debug->breakpoints, id, DP_ANY);
                if (!bp)
                    break;
                if (!pass) {
                    bp = bp->next;
                    continue;
                }
            }
            bp->hit_count++;
            if (bp->space == ADDR_SPACE_PHYSICAL) {
                out_printf("breakpoint hit at P:$%08X (PC=$%08X)\n", bp->addr, current_pc);
            } else {
                out_printf("breakpoint hit at $%08X\n", bp->addr);
            }
            event_emitf(GS_EVENT_STATE, "{\"event\":\"breakpoint_hit\",\"pc\":%u,\"addr\":%u}", current_pc, bp->addr);
            // The next run resumes past this instruction (struct debug)
            debug->skip_pending = true;
            debug->skip_pc = current_pc;
            return true;
        }
        bp = bp->next;
    }
    return false;
}

// Record the PC the next instruction starts at: at the start of a run, and
// after an interrupt moved the PC before anything executed (scheduler).
void debug_note_pc(void) {
    debug_t *debug = system_debug();
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    if (debug && dif)
        debug->prev_pc = dif->get_pc(dif->ctx);
}

// After a sprint that ran without per-instruction probes: true (and the
// flag cleared) when a watchpoint fired inside it, so the machine stops.
bool debug_take_watch_hit(debug_t *debug) {
    if (!debug || !debug->watch_hit)
        return false;
    debug->watch_hit = false;
    return true;
}

// The operator moved the PC (machine.cpu.pc = …): a resume skip armed for
// another address protects nothing now, and left armed it would swallow the
// next legitimate hit there (#474).
void debug_pc_written(uint32_t pc) {
    debug_t *debug = system_debug();
    if (debug && debug->skip_pending && pc != debug->skip_pc)
        debug->skip_pending = false;
}

// Check if execution should break and trace current instruction
int debug_break_and_trace(void) {
    debug_t *debug = system_debug();
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    if (!debug || !dif)
        return false;
    bool stop = false;
    uint32_t current_pc = dif->get_pc(dif->ctx);

    // A watchpoint fired inside the instruction that just executed: stop
    // here, on the instruction after the access (#180).
    if (debug->watch_hit) {
        debug->watch_hit = false;
        stop = true;
    }

    // The resume skip (see struct debug): spent once the instruction it
    // protects has executed, or used here if control is back at it first.
    bool skip = false;
    if (debug->skip_pending) {
        if (debug->prev_pc == debug->skip_pc) {
            debug->skip_pending = false;
        } else if (current_pc == debug->skip_pc) {
            debug->skip_pending = false;
            skip = true;
        }
    }
    debug->prev_pc = current_pc;

    // Check for breakpoints at the current PC (the filter rules out most PCs
    // without walking the list)
    if (!skip && (debug->bp_any_physical || (debug->bp_pc_filter & bp_filter_bit(current_pc))) &&
        check_breakpoints(debug, current_pc))
        stop = true;

    // Check for logpoints at current PC (these don't stop execution).
    // Match on either the logical PC (install-time VA) or the exact physical
    // address (catches the same physical instruction reached via a different
    // VA — e.g. user and supervisor mappings of shared kernel code).
    uint32_t phys_pc_addr = 0;
    bool phys_pc_resolved = false;
    bool phys_pc_valid = false;
    for (logpoint_t *lp = debug->pc_logpoints; lp; lp = lp->kind_next) {
        bool hit = (current_pc >= lp->addr && current_pc <= lp->end_addr);
        if (!hit && lp->has_phys) {
            // Lazy-translate once across all logpoints with a phys range.
            if (!phys_pc_resolved) {
                bool is_identity;
                phys_pc_addr = debug_translate_pc(current_pc, &is_identity, &phys_pc_valid);
                phys_pc_resolved = true;
            }
            if (phys_pc_valid && phys_pc_addr >= lp->start_phys && phys_pc_addr <= lp->end_phys)
                hit = true;
        }
        if (hit) {
            lp->hit_count++;
            if (!lp_record_on(lp))
                continue;
            int id = lp->id;
            uint32_t span = lp_emit(lp, LP_ACCESS_EXEC, current_pc, 0, 0, 0);
            // The templates may edit the list: re-find this entry
            lp = lp_list_by_id(debug->logpoints, id, DP_ANY);
            if (!lp)
                break;
            // A call span: remember where the function returns to
            if (lp->call && span && lp->n_calls < LP_CALLS_MAX) {
                lp->calls[lp->n_calls].ret = lp_return_address();
                lp->calls[lp->n_calls].span = span;
                lp->n_calls++;
                debug->lp_calls_pending++;
            }
        }
    }
    // Calls in flight: their returns end their spans
    if (debug->lp_calls_pending)
        lp_check_returns(debug, current_pc);

    if (debug->trace_buffer) {
        // Standard ring buffer: advance tail past the slot we're about to
        // clobber BEFORE the write, so the just-written entry survives the
        // wrap.  Previous order (write then check-and-advance-tail) lost
        // the newest entry the moment the buffer first filled.
        int next_head = (debug->trace_head + 1) % debug->trace_buffer_size;
        if (next_head == debug->trace_tail)
            debug->trace_tail = (debug->trace_tail + 1) % debug->trace_buffer_size;
        debug->trace_buffer[debug->trace_head] = current_pc;
        debug->trace_head = next_head;
    }

    // Record PC in new trace entries buffer
    if (debug->trace_entries) {
        trace_add_pc_entry(debug, current_pc);
    }

    return stop;
}

// Helper: free one breakpoint, releasing its per-entry object_t (which
// fires invalidators on any held node_t). Used by every code path that
// removes a breakpoint so the invalidation discipline is uniform.
static void free_breakpoint(breakpoint_t *bp) {
    if (!bp)
        return;
    if (bp->entry_object) {
        object_delete(bp->entry_object);
        bp->entry_object = NULL;
    }
    if (bp->condition)
        free(bp->condition);
    free(bp);
}

// Delete the breakpoint with this sparse stable id; false if none has it
static bool delete_breakpoint_by_id(debug_t *debug, int id) {
    breakpoint_t *bp = bp_list_unlink(&debug->breakpoints, id, DP_ANY);
    if (!bp)
        return false;
    free_breakpoint(bp);
    index_breakpoints(debug);
    return true;
}

// Delete all breakpoints; returns the number deleted
static int delete_all_breakpoints(debug_t *debug) {
    int count = bp_list_free_where(&debug->breakpoints, DP_ANY, free_breakpoint);
    index_breakpoints(debug);
    return count;
}

// Check if tracing is active (for log capture hook)
// The ACTIVE machine's trace: a log line goes there whichever machine wrote
// it, including one being built alongside it.
int debug_trace_is_active(void) {
    config_t *cfg = system_running();
    debug_t *debug = cfg ? cfg->debugger : NULL;
    return debug && debug->trace_entries != NULL;
}

// True when something must be checked after every instruction, so the
// scheduler single-steps: an enabled breakpoint, a PC logpoint (or a call
// span awaiting its return), an enabled watchpoint or memory logpoint, or the
// trace.  Disabled entries are kept in their lists but never fire, so they do
// not cost the machine its sprints.  Computed afresh on each call (once per
// scheduler run, not per instruction), so an enable/disable needs no index.
bool debug_active(debug_t *debug) {
    if (!debug)
        return false;
    bool probe = debug->trace_buffer != NULL || debug->pc_logpoints != NULL || debug->lp_calls_pending > 0;
    for (breakpoint_t *bp = debug->breakpoints; bp && !probe; bp = bp->next)
        probe = !bp->disabled;
    // Memory logpoints and watchpoints fire from the memory hook, which needs
    // no per-instruction probe where the core keeps its PC exact at every
    // memory access (mem_hook_runs_free); elsewhere they step as before.
    if (!probe && !mem_hook_runs_free())
        for (logpoint_t *lp = debug->mem_logpoints; lp && !probe; lp = lp->kind_next)
            probe = !lp->disabled;
    // Not probing: a pending resume skip has nothing left to protect
    if (!probe)
        debug->skip_pending = false;
    return probe;
}

// Capture a log message to the trace buffer
void debug_trace_capture_log(const char *line) {
    if (!system_is_initialized() || !line)
        return;
    debug_t *debug = system_debug();
    if (!debug)
        return;

    // Only capture if trace entries buffer is active
    if (!debug->trace_entries)
        return;

    // Allocate log buffer on first use
    if (!debug->trace_log_buffer) {
        debug->trace_log_buffer_size = 0x100000; // 1M log entries
        debug->trace_log_buffer = calloc(debug->trace_log_buffer_size, sizeof(trace_log_msg_t));
        if (!debug->trace_log_buffer)
            return;
        debug->trace_log_head = 0;
        debug->trace_log_count = 0;
    }

    // Store log message in log buffer
    uint32_t log_idx = debug->trace_log_head;

    // Free old message if overwriting
    if (debug->trace_log_buffer[log_idx].text) {
        free(debug->trace_log_buffer[log_idx].text);
    }

    // Strip trailing newline if present
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\n') {
        debug->trace_log_buffer[log_idx].text = strndup(line, len - 1);
    } else {
        debug->trace_log_buffer[log_idx].text = strdup(line);
    }

    // Advance log buffer head
    debug->trace_log_head = (debug->trace_log_head + 1) % debug->trace_log_buffer_size;
    debug->trace_log_count++;

    // Add trace entry referencing this log
    uint32_t entry_idx = debug->trace_entries_head;
    debug->trace_entries[entry_idx].kind = TRACE_ENTRY_LOG;
    debug->trace_entries[entry_idx].value = log_idx;

    // Advance entries head
    debug->trace_entries_head = (debug->trace_entries_head + 1) % debug->trace_entries_size;
    if (debug->trace_entries_head == debug->trace_entries_tail) {
        debug->trace_entries_tail = (debug->trace_entries_tail + 1) % debug->trace_entries_size;
    }
}

// Helper to add a PC entry to the trace
static void trace_add_pc_entry(debug_t *debug, uint32_t pc) {
    if (!debug->trace_entries)
        return;

    uint32_t entry_idx = debug->trace_entries_head;
    debug->trace_entries[entry_idx].kind = TRACE_ENTRY_PC;
    debug->trace_entries[entry_idx].value = pc;

    debug->trace_entries_head = (debug->trace_entries_head + 1) % debug->trace_entries_size;
    if (debug->trace_entries_head == debug->trace_entries_tail) {
        debug->trace_entries_tail = (debug->trace_entries_tail + 1) % debug->trace_entries_size;
    }
}

// ────────────────────────────────────────────────────────────────────────────
// Screenshot command - save emulated screen as PNG
// ────────────────────────────────────────────────────────────────────────────
//
// Pixel-format support: 1/2/4/8 bpp indexed (through the display's CLUT),
// 16-bit 555/565 and 32-bit XRGB; any other format is a hard error.

// Write 32-bit big-endian value to buffer
// Write a PNG chunk to file
static int write_png_chunk(FILE *fp, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t header[8];
    // Write length (big-endian)
    WR_BE32(header, len);
    // Write type
    memcpy(header + 4, type, 4);
    if (fwrite(header, 1, 8, fp) != 8)
        return -1;

    // Write data (if any)
    if (len > 0 && data) {
        if (fwrite(data, 1, len, fp) != len)
            return -1;
    }

    // CRC over type + data
    uint32_t crc = codec_crc32(codec_crc32(0, header + 4, 4), data, len > 0 && data ? len : 0);

    // Write CRC (big-endian)
    uint8_t crc_buf[4];
    WR_BE32(crc_buf, crc);
    if (fwrite(crc_buf, 1, 4, fp) != 4)
        return -1;

    return 0;
}

// Deflate `src` into a complete zlib stream (codec.h; level 6, the depth
// screenshots have always been encoded at).  Returns a malloc'd buffer, or
// NULL on OOM.
static uint8_t *zlib_compress(const uint8_t *src, size_t len, size_t *out_len) {
    size_t cap = codec_enc_bound(CODEC_ZLIB, len);
    uint8_t *out = malloc(cap);
    int64_t n = out ? codec_encode(CODEC_ZLIB, 6, src, len, out, cap) : -1;
    if (n < 0) {
        free(out);
        return NULL;
    }
    *out_len = (size_t)n;
    return out;
}

// Calculate a simple checksum of the framebuffer for fast screen comparison.
// v1 hashes every byte of `bits`; CLUT inclusion (so palette-only changes
// hash differently) lands with the indexed/direct format expansion.
uint32_t framebuffer_checksum(const display_t *d) {
    if (!d || !d->bits)
        return 0;
    const size_t fb_bytes = (size_t)d->stride * d->height;
    uint32_t checksum = 0;
    for (size_t i = 0; i < fb_bytes; i++) {
        checksum = checksum * 31 + d->bits[i];
    }
    return checksum;
}

// Calculate checksum for a region of the framebuffer (top, left, bottom, right)
// Region is specified in pixels.

uint32_t framebuffer_region_checksum(const display_t *d, int top, int left, int bottom, int right) {
    if (!d || !d->bits)
        return 0;
    // Colour displays: hash the bytes backing each row's span.  Before this,
    // every format except 1 bpp returned 0 — silently, so a caller comparing
    // two regions on an 8 bpp machine compared 0 with 0 and could never see
    // a difference.  That is how av-speech-recognition.spec.ts came to
    // "prove" a Finder window had not opened when it had never been able to
    // tell.  1 bpp keeps its exact bit-packing walk below so existing
    // baselines are unchanged.
    if (d->format != PIXEL_1BPP_MSB) {
        // display.h owns bits-per-pixel.  This was a third
        // copy of that switch, with a 0 return meaning "not a format I can
        // walk"; display_bpp answers for every format in the enum and faults
        // on anything else, so the sentinel had nothing left to signal.
        unsigned bpp = display_bpp(d->format);
        // Byte span of the row segment, rounded outwards for sub-byte
        // formats (a partial byte still changes when the region does).
        size_t first = ((size_t)left * bpp) / 8;
        size_t last = (((size_t)right * bpp) + 7) / 8; // exclusive
        uint32_t checksum = 0;
        for (int y = top; y < bottom; y++) {
            const uint8_t *row = d->bits + (size_t)y * d->stride;
            for (size_t i = first; i < last; i++)
                checksum = checksum * 31 + row[i];
        }
        return checksum;
    }
    const uint8_t *fb = d->bits;
    const uint32_t stride = d->stride;
    uint32_t checksum = 0;

    // Process each row in the region.  The byte accumulator must reset at
    // each row boundary (independent of `left % 8`), so we initialise it
    // here rather than relying on byte_bit==7 inside the loop — that path
    // fires only when `left` is byte-aligned and would leak bits across
    // rows otherwise.
    for (int y = top; y < bottom; y++) {
        uint8_t accum_byte = 0;
        // Process each pixel in the row, packing into bytes
        for (int x = left; x < right; x++) {
            int byte_idx = y * (int)stride + (x / 8);
            int bit_idx = 7 - (x % 8); // MSB first
            int bit = (fb[byte_idx] >> bit_idx) & 1;

            int rel_x = x - left;
            int byte_bit = 7 - (rel_x % 8);
            if (byte_bit == 7)
                accum_byte = 0; // Start new byte
            if (bit)
                accum_byte |= (1 << byte_bit);
            if (byte_bit == 0 || x == right - 1) {
                checksum = checksum * 31 + accum_byte;
                accum_byte = 0;
            }
        }
    }
    return checksum;
}

// ────────────────────────────────────────────────────────────────────────────
// PNG reading for --match comparison
// ────────────────────────────────────────────────────────────────────────────

// Read 32-bit big-endian value from buffer
// Convert one row of a live framebuffer to packed RGBA (no PNG filter
// byte).  Pulled out of save_framebuffer_as_png so screen.match can
// compare any pixel format against an RGBA reference PNG without
// going through a temp PNG round-trip.
//
// `out_rgba` must point to at least `width * 4` bytes.
static void framebuffer_row_to_rgba(const display_t *d, int y, uint8_t *out_rgba) {
    // The conversion itself is display.h's (display_row_to_rgba): it was
    // written twice in this file, byte for byte, and the PNG writer below is
    // the other copy.
    display_row_to_rgba(d, (uint32_t)y, out_rgba);
}

// Whether display d can be converted to RGBA by framebuffer_row_to_rgba:
// it has a framebuffer, a pixel format the converter knows and, when
// indexed, a CLUT.  Prints why not (`verb` names the PNG operation, "match"
// or "save") and returns -1; 0 when it can.
static int framebuffer_check_exportable(const display_t *d, const char *verb) {
    if (!d || !d->bits) {
        out_printf("Error: No active display.\n");
        return -1;
    }
    switch (d->format) {
    case PIXEL_1BPP_MSB:
    case PIXEL_2BPP_MSB:
    case PIXEL_4BPP_MSB:
    case PIXEL_8BPP:
    case PIXEL_16BPP_555:
    case PIXEL_16BPP_565:
    case PIXEL_32BPP_XRGB:
        break;
    default:
        out_printf("Error: PNG %s: unsupported pixel format %d.\n", verb, (int)d->format);
        return -1;
    }
    if ((d->format == PIXEL_2BPP_MSB || d->format == PIXEL_4BPP_MSB || d->format == PIXEL_8BPP) &&
        (!d->clut || d->clut_len == 0)) {
        out_printf("Error: PNG %s: indexed format with no CLUT.\n", verb);
        return -1;
    }
    return 0;
}

// The Paeth predictor (PNG spec §9.4): whichever of left, up and upper-left
// is closest to left + up - upper-left
static uint8_t png_paeth(uint8_t a, uint8_t b, uint8_t c) {
    int p = (int)a + (int)b - (int)c;
    int pa = abs(p - (int)a), pb = abs(p - (int)b), pc = abs(p - (int)c);
    if (pa <= pb && pa <= pc)
        return a;
    return pb <= pc ? b : c;
}

// Reverse the per-row filters of an inflated, non-interlaced 8-bit image:
// `rows` rows of `row_size` bytes, each a filter-type byte then the
// scanline, `bpp` bytes per pixel.  Works in place, top to bottom, so each
// row is predicted from the reconstructed row above.  False on a filter
// type outside 0..4.
static bool png_unfilter(uint8_t *data, size_t row_size, size_t rows, size_t bpp) {
    size_t n = row_size - 1;
    for (size_t y = 0; y < rows; y++) {
        uint8_t *row = data + y * row_size;
        uint8_t ft = row[0];
        uint8_t *cur = row + 1;
        // The row above (reconstructed already); the first row has none
        const uint8_t *up = y ? data + (y - 1) * row_size + 1 : NULL;
        for (size_t i = 0; i < n; i++) {
            uint8_t a = i >= bpp ? cur[i - bpp] : 0; // left
            uint8_t b = up ? up[i] : 0; // above
            uint8_t c = (up && i >= bpp) ? up[i - bpp] : 0; // upper-left
            switch (ft) {
            case 0:
                break;
            case 1:
                cur[i] = (uint8_t)(cur[i] + a);
                break;
            case 2:
                cur[i] = (uint8_t)(cur[i] + b);
                break;
            case 3:
                cur[i] = (uint8_t)(cur[i] + (uint8_t)(((unsigned)a + b) >> 1));
                break;
            case 4:
                cur[i] = (uint8_t)(cur[i] + png_paeth(a, b, c));
                break;
            default:
                return false;
            }
        }
        row[0] = 0; // now plain data
    }
    return true;
}

// Largest PNG load_png_to_rgba reads.
#define PNG_FILE_MAX (64u << 20)

// Load a PNG file and decode it to packed RGBA (8 bits per channel, 4
// bytes per pixel, no filter bytes).  Used by screen.match's
// RGBA-vs-RGBA comparison path; works with any PNG color type that
// save_framebuffer_as_png emits (RGBA) or that older 1bpp tooling
// might have produced (grayscale, RGB).  `out_rgba` must be at least
// `expected_width * expected_height * 4` bytes.  Returns 0 / -1.
static int load_png_to_rgba(const char *filename, int expected_width, int expected_height, uint8_t *out_rgba) {
    uint8_t *file_data = NULL;
    size_t file_size = 0;
    // A reference screenshot is a few MB at most
    int rc = read_file(filename, PNG_FILE_MAX, &file_data, &file_size);
    if (rc != 0) {
        out_printf("Error: Cannot read '%s': %s.\n", filename, strerror(-rc));
        return -1;
    }

    static const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (file_size < 8 || memcmp(file_data, png_sig, 8) != 0) {
        free(file_data);
        out_printf("Error: Not a valid PNG file.\n");
        return -1;
    }

    size_t pos = 8;
    int width = 0, height = 0, bit_depth = 0, color_type = 0, interlace = 0;
    uint8_t *idat_data = NULL;
    size_t idat_len = 0;
    size_t idat_capacity = 0;
    while (pos + 12 <= (size_t)file_size) {
        uint32_t chunk_len = RD_BE32(file_data + pos);
        // The chunk body plus its CRC must lie inside the file
        if (chunk_len > (size_t)file_size - pos - 12) {
            free(idat_data);
            free(file_data);
            out_printf("Error: Truncated PNG chunk.\n");
            return -1;
        }
        char chunk_type[5];
        memcpy(chunk_type, file_data + pos + 4, 4);
        chunk_type[4] = '\0';
        if (strcmp(chunk_type, "IHDR") == 0 && chunk_len >= 13) {
            width = RD_BE32(file_data + pos + 8);
            height = RD_BE32(file_data + pos + 12);
            bit_depth = file_data[pos + 16];
            color_type = file_data[pos + 17];
            interlace = file_data[pos + 20];
        } else if (strcmp(chunk_type, "IDAT") == 0) {
            if (idat_len + chunk_len > idat_capacity) {
                idat_capacity = (idat_len + chunk_len) * 2;
                uint8_t *new_idat = realloc(idat_data, idat_capacity);
                if (!new_idat) {
                    free(idat_data);
                    free(file_data);
                    out_printf("Error: Out of memory.\n");
                    return -1;
                }
                idat_data = new_idat;
            }
            memcpy(idat_data + idat_len, file_data + pos + 8, chunk_len);
            idat_len += chunk_len;
        } else if (strcmp(chunk_type, "IEND") == 0) {
            break;
        }
        pos += 12 + chunk_len;
    }
    free(file_data);

    if (width != expected_width || height != expected_height) {
        free(idat_data);
        out_printf("Error: PNG dimensions %dx%d don't match screen %dx%d.\n", width, height, expected_width,
                   expected_height);
        return -1;
    }
    if (!idat_data || idat_len == 0) {
        free(idat_data);
        out_printf("Error: No image data in PNG.\n");
        return -1;
    }
    if (bit_depth != 8) {
        free(idat_data);
        out_printf("Error: PNG bit depth %d unsupported (only 8).\n", bit_depth);
        return -1;
    }
    if (interlace != 0) {
        free(idat_data);
        out_printf("Error: interlaced PNG unsupported (re-save it without interlacing).\n");
        return -1;
    }

    size_t raw_size = 0;
    // At most 8-bit RGBA plus a filter byte per row, at dimensions already
    // checked against the screen.
    size_t raw_max = (size_t)height * (1 + (size_t)width * 4);
    uint8_t *raw_data = codec_decode_alloc(CODEC_ZLIB, idat_data, idat_len, raw_max, &raw_size, NULL);
    free(idat_data);
    if (!raw_data) {
        out_printf("Error: Failed to decompress PNG..\n");
        return -1;
    }

    size_t bpp_in;
    if (color_type == 6)
        bpp_in = 4; // RGBA
    else if (color_type == 2)
        bpp_in = 3; // RGB
    else if (color_type == 0)
        bpp_in = 1; // Grayscale
    else {
        free(raw_data);
        out_printf("Error: Unsupported PNG color type %d.\n", color_type);
        return -1;
    }
    size_t row_size = 1 + (size_t)width * bpp_in;
    if (raw_size != row_size * (size_t)height) {
        free(raw_data);
        out_printf("Error: PNG data size mismatch (got %zu, expected %zu).\n", raw_size, row_size * (size_t)height);
        return -1;
    }

    // Undo each row's filter in place (PNG spec §9: None, Sub, Up, Average,
    // Paeth), against the already-unfiltered row above
    if (!png_unfilter(raw_data, row_size, (size_t)height, bpp_in)) {
        free(raw_data);
        out_printf("Error: PNG row has an invalid filter type.\n");
        return -1;
    }

    for (int y = 0; y < height; y++) {
        const uint8_t *row = raw_data + (size_t)y * row_size + 1; // past the filter byte
        uint8_t *out_row = out_rgba + (size_t)y * (size_t)width * 4;
        for (int x = 0; x < width; x++) {
            uint8_t r, g, b, a;
            if (color_type == 6) {
                r = row[x * 4 + 0];
                g = row[x * 4 + 1];
                b = row[x * 4 + 2];
                a = row[x * 4 + 3];
            } else if (color_type == 2) {
                r = row[x * 3 + 0];
                g = row[x * 3 + 1];
                b = row[x * 3 + 2];
                a = 255;
            } else { // grayscale
                r = g = b = row[x];
                a = 255;
            }
            out_row[x * 4 + 0] = r;
            out_row[x * 4 + 1] = g;
            out_row[x * 4 + 2] = b;
            out_row[x * 4 + 3] = a;
        }
    }
    free(raw_data);
    return 0;
}

// The last reference PNG decoded for a screen compare, kept so a polling
// screen.matches does not re-read and re-inflate the file on every call.
// Keyed by path, size, modification time and the screen's geometry; a
// re-saved file (match_or_save) changes its time or size and is re-read.
static struct {
    char *path;
    off_t size;
    time_t mtime;
    int width, height;
    uint8_t *rgba;
} s_png_cache;

// load_png_to_rgba through s_png_cache
static int load_png_cached(const char *filename, int width, int height, uint8_t *out_rgba) {
    struct stat st;
    size_t bytes = (size_t)width * (size_t)height * 4;
    bool have_stat = stat(filename, &st) == 0;
    if (have_stat && s_png_cache.rgba && s_png_cache.width == width && s_png_cache.height == height &&
        s_png_cache.size == st.st_size && s_png_cache.mtime == st.st_mtime && strcmp(s_png_cache.path, filename) == 0) {
        memcpy(out_rgba, s_png_cache.rgba, bytes);
        return 0;
    }
    int rc = load_png_to_rgba(filename, width, height, out_rgba);
    if (rc < 0 || !have_stat)
        return rc;
    // Remember this one (best effort: a failed allocation just skips caching)
    uint8_t *copy = malloc(bytes);
    char *path = strdup(filename);
    if (!copy || !path) {
        free(copy);
        free(path);
        return rc;
    }
    memcpy(copy, out_rgba, bytes);
    free(s_png_cache.rgba);
    free(s_png_cache.path);
    s_png_cache.rgba = copy;
    s_png_cache.path = path;
    s_png_cache.size = st.st_size;
    s_png_cache.mtime = st.st_mtime;
    s_png_cache.width = width;
    s_png_cache.height = height;
    return rc;
}

// Public wrapper over load_png_to_rgba (debug.h): lets subsystems outside
// debug.c (machine.videoin.load) reuse the golden PNG decoder.
int debug_load_png_rgba(const char *filename, int width, int height, uint8_t *out_rgba) {
    return load_png_to_rgba(filename, width, height, out_rgba);
}

// Compare current framebuffer with a reference PNG file.
// Returns 0 if match, 1 if mismatch, -1 on error.
//
// Compares in RGBA space (8 bits per channel, 4 bytes per pixel) so
// every pixel format save_framebuffer_as_png supports — 1/2/4/8 bpp
// indexed, 16-bit 5-5-5, and 32-bit XRGB — also matches.  Indexed
// formats need the live CLUT to be populated; if the framebuffer is
// indexed and the CLUT is empty (e.g. screenshot before the OS has
// uploaded a palette) the live conversion will see clut_len == 0 and
// the colour bytes will be zero, which won't match a real reference
// — that's intentional, the test should screenshot post-CLUT-load.
//
// `exclude_rects` points to `n_rects` consecutive {top, left, bottom,
// right} quads (half-open).  Those pixels are zeroed in BOTH the live and
// reference buffers before the compare, so any phase-dependent content
// there is ignored.  Callers must validate the bounds; out-of-range values
// are clamped defensively here.
//
// More than one region because a single frame can carry more than one
// phase-dependent field, and a bounding box over both would blank whatever
// sits between them.  The About This Macintosh rows are the case that
// forced it: the menu-bar clock in the top right AND the Finder's "Largest
// Unused Block" figure lower down, with "Total Memory" -- an assertion the
// row exists to make -- sitting between the two.
int match_framebuffer_with_png(const display_t *d, const char *filename, const int *exclude_rects, int n_rects) {
    if (framebuffer_check_exportable(d, "match") < 0)
        return -1;

    const size_t rgba_bytes = (size_t)d->width * (size_t)d->height * 4;
    uint8_t *fb_rgba = malloc(rgba_bytes);
    uint8_t *ref_rgba = malloc(rgba_bytes);
    if (!fb_rgba || !ref_rgba) {
        free(fb_rgba);
        free(ref_rgba);
        out_printf("Error: Out of memory.\n");
        return -1;
    }
    for (uint32_t y = 0; y < d->height; y++)
        framebuffer_row_to_rgba(d, (int)y, fb_rgba + (size_t)y * d->width * 4);
    if (load_png_cached(filename, (int)d->width, (int)d->height, ref_rgba) < 0) {
        free(fb_rgba);
        free(ref_rgba);
        return -1;
    }
    // Mask the excluded region (if any) in both buffers so phase-dependent
    // pixels there don't affect the compare.  Clamp to the framebuffer.
    for (int r = 0; exclude_rects && r < n_rects; r++) {
        const int *q = exclude_rects + r * 4;
        int top = q[0], left = q[1], bottom = q[2], right = q[3];
        if (top < 0)
            top = 0;
        if (left < 0)
            left = 0;
        if (bottom > (int)d->height)
            bottom = (int)d->height;
        if (right > (int)d->width)
            right = (int)d->width;
        // A rect wholly off-screen or inverted after clamping masks nothing
        if (right <= left || bottom <= top)
            continue;
        for (int y = top; y < bottom; y++) {
            size_t off = ((size_t)y * d->width + left) * 4;
            size_t span = (size_t)(right - left) * 4;
            memset(fb_rgba + off, 0, span);
            memset(ref_rgba + off, 0, span);
        }
    }
    int match = (memcmp(fb_rgba, ref_rgba, rgba_bytes) == 0);
    free(fb_rgba);
    free(ref_rgba);
    return match ? 0 : 1;
}

// Save framebuffer as PNG to the given file path.
// Emits an 8-bit RGBA truecolour PNG whatever the display's pixel format;
// indexed formats are decoded through the display's CLUT.
int save_framebuffer_as_png(const display_t *d, const char *filename) {
    if (framebuffer_check_exportable(d, "save") < 0)
        return -1;
    const int width = (int)d->width;
    const int height = (int)d->height;

    // Open output file
    FILE *fp = fopen(filename, "wb");
    if (!fp) {
        out_printf("Error: Cannot open file '%s' for writing.\n", filename);
        return -1;
    }

    // PNG signature
    static const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (fwrite(png_sig, 1, 8, fp) != 8)
        goto write_error;

    // IHDR chunk: width, height, bit depth, color type, compression, filter, interlace
    // bit depth = 8, color type = 6 (RGBA)
    uint8_t ihdr[13];
    WR_BE32(ihdr, (uint32_t)width);
    WR_BE32(ihdr + 4, (uint32_t)height);
    ihdr[8] = 8; // bit depth (8 bits per channel)
    ihdr[9] = 6; // color type (RGBA)
    ihdr[10] = 0; // compression method (deflate)
    ihdr[11] = 0; // filter method
    ihdr[12] = 0; // interlace method (none)
    if (write_png_chunk(fp, "IHDR", ihdr, 13) < 0)
        goto write_error;

    // Prepare uncompressed image data with filter bytes
    // Each row: 1 filter byte (0 = none) + width * 4 bytes (RGBA)
    size_t row_size = 1 + (size_t)width * 4;
    size_t raw_size = row_size * (size_t)height;
    uint8_t *raw_data = malloc(raw_size);
    if (!raw_data) {
        out_printf("Error: Out of memory.\n");
        fclose(fp);
        return -1;
    }

    // Convert framebuffer to 8-bit RGBA, one row at a time.  The per-pixel
    // decode is display.h's, shared with framebuffer_row_to_rgba above and
    // with the object model -- this was a second, byte-identical copy of that
    // switch.  `row + 1` steps past the PNG filter byte.
    for (int y = 0; y < height; y++) {
        uint8_t *row = raw_data + y * row_size;
        row[0] = 0; // filter byte: none
        display_row_to_rgba(d, (uint32_t)y, row + 1);
    }

    // Deflate the filtered scanlines into a zlib stream.  A 640x480 screen is
    // 1.2 MB raw and about 12 KB compressed, which is what makes committing a
    // reference image per test milestone reasonable.
    size_t zpos = 0;
    uint8_t *zlib_data = zlib_compress(raw_data, raw_size, &zpos);
    free(raw_data);
    if (!zlib_data) {
        out_printf("Error: Out of memory.\n");
        fclose(fp);
        return -1;
    }

    // Write IDAT chunk
    if (write_png_chunk(fp, "IDAT", zlib_data, (uint32_t)zpos) < 0) {
        free(zlib_data);
        goto write_error;
    }
    free(zlib_data);

    // Write IEND chunk (empty)
    if (write_png_chunk(fp, "IEND", NULL, 0) < 0)
        goto write_error;

    fclose(fp);
    out_printf("Screenshot saved to '%s' (%dx%d).\n", filename, width, height);
    return 0;

write_error:
    out_printf("Error: Failed to write to file '%s'.\n", filename);
    fclose(fp);
    return -1;
}

// ============================================================================
// Configurable status line / prompt (IMP-308)
// ============================================================================

// Process-wide (one prompt setting for every shell connection), written by
// the platform's CLI parsing and read by whichever thread renders a prompt,
// so it is accessed atomically.
static bool g_prompt_enabled = true;

// Check if prompt/status line is enabled
bool debug_prompt_enabled(void) {
    return __atomic_load_n(&g_prompt_enabled, __ATOMIC_RELAXED);
}

// Set prompt default at startup (e.g. from --no-prompt CLI flag).
// Persists across all subsequent client connections.
void debug_set_prompt_default(bool enabled) {
    __atomic_store_n(&g_prompt_enabled, enabled, __ATOMIC_RELAXED);
}

// ============================================================================
// Logpoint management (IMP-604)
// ============================================================================

// Releases a memory logpoint's page refcounts in the current machine's
// memory map, once (a PC logpoint holds none)
static void lp_release_pages(logpoint_t *lp) {
    if (lp->pages_released)
        return;
    lp->pages_released = true;
    if (lp->kind != LP_KIND_PC) {
        if (lp->space == ADDR_SPACE_LOGICAL) {
            uint32_t start_page = lp->addr >> MEM_PAGE_SHIFT;
            uint32_t end_page = lp->end_addr >> MEM_PAGE_SHIFT;
            memory_logpoint_uninstall(start_page, end_page);
        }
        // Physical range tracked separately; populated for both LOGICAL
        // (when MMU was enabled at install) and PHYSICAL logpoints.
        if (lp->has_phys_pages)
            memory_logpoint_uninstall_phys(lp->start_phys_page, lp->end_phys_page);
    }
}

// Frees one logpoint node, releasing memory-logpoint page refcounts too
static void free_logpoint_now(logpoint_t *lp) {
    if (!lp)
        return;
    lp_release_pages(lp);
    if (lp->entry_object) {
        object_delete(lp->entry_object);
        lp->entry_object = NULL;
    }
    if (lp->message)
        free(lp->message);
    lp_free_event(lp);
    free(lp);
}

// Frees one unlinked logpoint node, or, while a hit is being handled, queues
// it until that hit is done (lp_release)
static void free_logpoint(logpoint_t *lp) {
    if (!lp)
        return;
    if (s_lp_hold > 0) {
        lp->next = s_lp_deferred;
        s_lp_deferred = lp;
        return;
    }
    free_logpoint_now(lp);
}

// Delete the logpoint or watchpoint with this sparse stable id; false if
// none has it
static bool delete_logpoint_by_id(debug_t *debug, int id) {
    logpoint_t *lp = lp_list_unlink(&debug->logpoints, id, DP_ANY);
    if (!lp)
        return false;
    free_logpoint(lp);
    index_logpoints(debug);
    return true;
}

// Remove every entry of one collection -- the logpoints (stops == false) or
// the watchpoints (stops == true) -- and keep the other's.  Returns the
// number deleted.
static int delete_all_where(debug_t *debug, bool stops) {
    if (!debug)
        return 0;
    int count = lp_list_free_where(&debug->logpoints, stops, free_logpoint);
    index_logpoints(debug);
    return count;
}

static int delete_all_logpoints(debug_t *debug) {
    return delete_all_where(debug, false);
}

static int delete_all_watchpoints(debug_t *debug) {
    return delete_all_where(debug, true);
}

// Replace the condition string (NULL or empty clears it); takes a copy
static void breakpoint_set_condition(breakpoint_t *bp, const char *expr) {
    if (!bp)
        return;
    char *copy = (expr && *expr) ? strdup(expr) : NULL;
    if (bp->condition)
        free(bp->condition);
    bp->condition = copy;
}

// ============================================================================
// Lifecycle: Constructor
// ============================================================================

debug_t *debug_init(void) {
    debug_t *debug = (debug_t *)calloc(1, sizeof(debug_t));
    if (!debug) {
        return NULL;
    }

    // Object-tree binding — instance_data on the debug node and its
    // collection / mac children is the debug_t* itself: machine.debug, the
    // machine's (never saved).  The machine is built as the running one, so
    // the node and the process-global memory-logpoint hook are its from
    // here until debug_cleanup.
    debug->object = object_new(&debug_class, debug, "debug");
    if (debug->object) {
        object_set_order(debug->object, OBJ_ORDER_DEBUG);
        debug->bp_collection_object = object_new(&bp_collection_class, debug, "breakpoints");
        if (debug->bp_collection_object)
            object_attach(debug->object, debug->bp_collection_object);
        debug->lp_collection_object = object_new(&lp_collection_class, debug, "logpoints");
        if (debug->lp_collection_object)
            object_attach(debug->object, debug->lp_collection_object);
        debug->wp_collection_object = object_new(&wp_collection_class, debug, "watchpoints");
        if (debug->wp_collection_object)
            object_attach(debug->object, debug->wp_collection_object);
        debug->find_object = object_new(&find_class, debug, "find");
        if (debug->find_object) {
            object_set_label(debug->find_object, "Find");
            object_attach(debug->object, debug->find_object);
        }
        g_debug_mac_world_fn = debug_mac_world; // the disassembler's trap names follow debug.mac.mode
        debug->mac_object = object_new(&debug_mac_class, debug, "mac");
        if (debug->mac_object) {
            object_attach(debug->object, debug->mac_object);
            debug->mac_globals_object = object_new(&debug_mac_globals_class, debug, "globals");
            if (debug->mac_globals_object)
                object_attach(debug->mac_object, debug->mac_globals_object);
        }
        object_attach(machine_object(), debug->object);
    }
    g_mem_logpoint_hook = debug_memory_logpoint_hook;

    return debug;
}

// ============================================================================
// Lifecycle: Destructor
// ============================================================================

// Free all resources allocated by debug_init
void debug_cleanup(debug_t *debug) {
    if (!debug)
        return;

    // Tear down object-tree nodes before any of the underlying storage
    // is freed (entry objects fired by object_delete reference the
    // breakpoint_t / logpoint_t state). Children first, then root.
    // The CPU object may outlive this debugger (a machine torn down in parts)
    if (debug->exc_cpu) {
        object_unregister_invalidator(debug->exc_cpu, exc_cpu_forget, debug);
        debug->exc_cpu = NULL;
    }
    object_destroy(&debug->mac_globals_object);
    object_destroy(&debug->find_object);
    object_destroy(&debug->mac_object);
    object_destroy(&debug->lp_collection_object);
    object_destroy(&debug->wp_collection_object);
    object_destroy(&debug->bp_collection_object);
    object_destroy(&debug->object);

    // Free all breakpoints — via free_breakpoint() so the entry object
    // and condition string go with them (the same discipline every other
    // breakpoint-removal path follows).
    breakpoint_t *bp = debug->breakpoints;
    while (bp) {
        breakpoint_t *next = bp->next;
        free_breakpoint(bp);
        bp = next;
    }
    debug->breakpoints = NULL;

    // Free all logpoints (including their messages and memory-page refcounts).
    // The pages are released now, against this machine's memory map: when the
    // teardown runs inside a logpoint's template the rest of the free is
    // deferred to the end of that hit (lp_release), by which time another
    // machine may be current.
    logpoint_t *lp = debug->logpoints;
    while (lp) {
        logpoint_t *next = lp->next;
        lp_release_pages(lp);
        free_logpoint(lp);
        lp = next;
    }
    debug->logpoints = NULL;
    debug->pc_logpoints = NULL;
    debug->mem_logpoints = NULL;
    // The hook is the machine's, and the machine is going.
    g_mem_logpoint_hook = NULL;

    // Free trace log buffer entries
    if (debug->trace_log_buffer) {
        for (uint32_t i = 0; i < debug->trace_log_buffer_size; i++) {
            if (debug->trace_log_buffer[i].text) {
                free(debug->trace_log_buffer[i].text);
            }
        }
        free(debug->trace_log_buffer);
        debug->trace_log_buffer = NULL;
    }

    // Free trace entries buffer
    if (debug->trace_entries) {
        free(debug->trace_entries);
        debug->trace_entries = NULL;
    }

    // Free trace buffer
    if (debug->trace_buffer) {
        free(debug->trace_buffer);
        debug->trace_buffer = NULL;
    }

    // Free the debug structure itself
    free(debug);
}

// ────────────────────────────────────────────────────────────────────────────
// Target instruction trace diagnostic output
// ────────────────────────────────────────────────────────────────────────────

// Print recent instruction trace for debugging
void debug_print_target_trace(void) {
    if (!system_is_initialized())
        return;
    debug_t *dbg = system_debug();
    if (!dbg || !dbg->trace_buffer) {
        return;
    }

    out_printf("\n=== Target 68K instruction trace (most recent last) ===\n");

    if (dbg->trace_head == dbg->trace_tail) {
        out_printf("(empty)\n");
        return;
    }

    int i;
    for (i = dbg->trace_tail; i != dbg->trace_head; i = (i + 1) % dbg->trace_buffer_size) {
        char buf[160];
        debugger_disasm(buf, sizeof(buf), dbg->trace_buffer[i]);
        out_printf("%s\n", buf);
    }
}

// ────────────────────────────────────────────────────────────────────────────
// Assertion failure handler (coordinates all diagnostic output)
// ────────────────────────────────────────────────────────────────────────────

static debug_failure_hook_fn g_failure_hook;

void debug_set_failure_hook(debug_failure_hook_fn fn) {
    g_failure_hook = fn;
}

// Shared tail of gs_assert_fail and unimplemented_fail: dump what the host
// and the guest were doing, stop the machine, and hand the shell back.  Neither
// aborts -- a stopped machine with a message on it is worth more than a dead
// process, and in the browser it is the difference between a diagnosable page
// and a blank one.
static void diagnose_and_halt(const char *kind, const char *expr, const char *file, int line, const char *func) {
    platform_print_host_callstack();
    debug_mac_print_target_backtrace();
    debug_mac_print_process_info_header();
    debug_print_target_trace();

    out_printf("================================================\n\n");

    bool paused = false;
    scheduler_t *sched = system_scheduler();
    if (sched && scheduler_is_running(sched)) {
        scheduler_stop_reason(sched, SCHED_STOP_ASSERT);
        paused = true;
    }

    if (paused)
        out_printf("Emulation paused (%s); returning control to shell.\n", kind);
    else
        out_printf("Handled %s while scheduler idle; shell remains available.\n", kind);
    fflush(stdout);

    // Notify the platform layer (the browser tells its test harness; headless
    // fails the run).  Guarded against re-entry: a hook that itself trips an
    // assertion (a harness re-asserting during cleanup) would otherwise
    // recurse through gs_assert_fail without bound.
    static bool in_failure_hook = false;
    if (g_failure_hook && in_failure_hook) {
        out_printf("(%s raised inside the failure hook; not re-entering it)\n", kind);
    } else if (g_failure_hook) {
        in_failure_hook = true;
        g_failure_hook(kind, expr, file, line, func);
        in_failure_hook = false;
    }
}

// Prints the ASSERT banner: the failed expression and where it sits
static void print_assert_header(const char *expr, const char *file, int line, const char *func) {
    out_printf("\n\n==================== ASSERT ====================\n");
    if (expr && *expr)
        out_printf("Assertion failed: (%s)\n", expr);
    else
        out_printf("Assertion failed\n");
    out_printf("at %s:%d in %s\n", file ? file : "<unknown>", line, func ? func : "<unknown>");
}

// Main assertion failure handler (GS_ASSERT) - prints diagnostics and pauses execution
void gs_assert_fail(const char *expr, const char *file, int line, const char *func) {
    print_assert_header(expr, file, line, func);
    diagnose_and_halt("assertion", expr, file, line, func);
}

// Assertion failure handler with a message (GS_ASSERTF)
void gs_assert_failf(const char *expr, const char *file, int line, const char *func, const char *fmt, ...) {
    print_assert_header(expr, file, line, func);

    // Optional message
    if (fmt) {
        out_printf("Message: ");
        va_list ap;
        va_start(ap, fmt);
        out_vprintf(fmt, ap);
        va_end(ap);
        out_printf("\n");
    }

    diagnose_and_halt("assertion", expr, file, line, func);
}

// The unimplemented-function handler.  Same diagnostics and the same halt --
// what differs is the claim being made, so the banner says so and nothing here
// is compiled out by GS_FAST (see GS_UNIMPLEMENTED in gs_assert.h for why a
// release build is exactly where this one matters).
//
// The banner goes to stderr, unbuffered: if a platform's failure hook
// aborts -- the unit harness does -- a buffered stdout banner is lost at the
// moment it was written for.
void unimplemented_fail(const char *file, int line, const char *func, const char *fmt, ...) {
    fprintf(stderr, "\n\n============= UNIMPLEMENTED =============\n");
    if (fmt) {
        fprintf(stderr, "  ");
        va_list ap;
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "  at %s:%d in %s()\n", file ? file : "<unknown>", line, func ? func : "<unknown>");
    fprintf(stderr, "\n  The guest's request is legal for the hardware being emulated.\n");
    fprintf(stderr, "  This is a gap in Granny Smith, not a fault in the guest.\n");
    fflush(stderr);

    diagnose_and_halt("unimplemented function", NULL, file, line, func);
}

// === Object-model class descriptors =========================================
//
// `debug.breakpoints` / `debug.logpoints` are indexed children
// with sparse stable indices. Each entry is its own object_t whose
// instance_data is the underlying breakpoint_t / logpoint_t. The entry
// classes carry the per-entry attributes (addr, condition, hit_count,
// …) and a `remove()` method.

// --- breakpoint entry class -------------------------------------------------

// The entry object's breakpoint.  Never NULL: an entry object is deleted
// together with its record (free_breakpoint), so a live one always has it.
static breakpoint_t *bp_from(struct object *self) {
    return (breakpoint_t *)object_data(self);
}

// The address-space enumeration, declared ONCE.
//
// It was a VK_ENUM on the read side (bp.space, and lpe.kind's sibling) and a
// VK_STRING plus a hand-rolled strcmp on the two method ARGUMENTS, in this same
// file.  So reads were typed and writes were not: an unrecognised string
// silently meant "logical", nothing could complete the values, and
// object-model.md explicitly lists enum membership as something bodies must
// not re-check.
// Indexed by addr_space_t, so an addr_space_t converts to its VK_ENUM index
// unchanged; the assert keeps the table and the enum from drifting apart.
const char *const debug_space_values[] = {"logical", "physical", NULL};
#define DEBUG_SPACE_COUNT 2
_Static_assert(ADDR_SPACE_LOGICAL == 0 && ADDR_SPACE_PHYSICAL == 1 && DEBUG_SPACE_COUNT == ADDR_SPACE_PHYSICAL + 1,
               "debug_space_values must list every addr_space_t, in enum order");

static DEF_GETTER(bp_attr_addr) {
    breakpoint_t *bp = bp_from(self);
    value_t v = val_uint(4, bp->addr);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_GETTER(bp_attr_space) {
    breakpoint_t *bp = bp_from(self);
    return val_enum((int)bp->space, debug_space_values, DEBUG_SPACE_COUNT);
}

static DEF_GETTER(bp_attr_condition) {
    breakpoint_t *bp = bp_from(self);
    const char *c = bp->condition;
    return val_str(c ? c : "");
}

static DEF_SETTER(bp_attr_condition_set) {
    breakpoint_t *bp = bp_from(self);
    // Empty string clears the condition; one that does not parse is refused
    // and the old one stays.
    if (in.s && *in.s) {
        value_t err = check_breakpoint_condition(in.s);
        if (val_is_error(&err)) {
            value_free(&in);
            return err;
        }
    }
    breakpoint_set_condition(bp, (in.s && *in.s) ? in.s : NULL);
    value_free(&in);
    return val_none();
}

// Read `enabled`.
static DEF_GETTER(bp_attr_enabled) {
    breakpoint_t *bp = bp_from(self);
    return val_bool(!bp->disabled);
}

// Write `enabled`: false keeps the breakpoint but stops it firing.
static DEF_SETTER(bp_attr_enabled_set) {
    breakpoint_t *bp = bp_from(self);
    bp->disabled = !val_as_bool(&in);
    value_free(&in);
    return val_none();
}

static DEF_GETTER(bp_attr_hit_count) {
    breakpoint_t *bp = bp_from(self);
    return val_uint(4, bp->hit_count);
}

static DEF_GETTER(bp_attr_id) {
    breakpoint_t *bp = bp_from(self);
    return val_int(bp->id);
}

static DEF_METHOD(bp_method_remove) {
    breakpoint_t *bp = bp_from(self);
    if (!bp)
        return val_err("breakpoint already removed");
    debug_t *debug = system_debug();
    if (!debug)
        return val_err("debugger not initialised");
    int id = bp->id;
    if (!delete_breakpoint_by_id(debug, id))
        return val_err("breakpoint #%d not found", id);
    return val_none();
}

static const member_t bp_entry_members[] = {
    {.kind = MK_ATTR,
     .name = "addr",
     .doc = "Address this breakpoint watches, in the space named by `space`",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = bp_attr_addr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "space",
     .doc = "\"logical\" or \"physical\" — which address `addr` is in (they coincide with the MMU off)",
     .attr = {.type = VK_ENUM, .get = bp_attr_space, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "condition",
     .flags = 0,
     .doc = "Expression that must evaluate true for the breakpoint to stop; empty = always stop",
     .attr = {.type = VK_STRING, .get = bp_attr_condition, .set = bp_attr_condition_set}},
    {.kind = MK_ATTR,
     .name = "enabled",
     .flags = 0,
     .doc = "False keeps the breakpoint listed but stops it firing",
     .attr = {.type = VK_BOOL, .get = bp_attr_enabled, .set = bp_attr_enabled_set}},
    {.kind = MK_ATTR,
     .name = "hit_count",
     .doc = "Times this breakpoint has fired since it was added",
     .attr = {.type = VK_UINT, .get = bp_attr_hit_count, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Stable identifier; survives the removal of other breakpoints (indices do not)",
     .attr = {.type = VK_INT, .get = bp_attr_id, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "remove",
     .doc = "Remove this breakpoint",
     .flags = 0,
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = bp_method_remove}},
};

static const class_desc_t breakpoint_entry_class = {
    .name = "breakpoint",
    .members = bp_entry_members,
    .n_members = sizeof(bp_entry_members) / sizeof(bp_entry_members[0]),
};

static struct object *make_breakpoint_object(breakpoint_t *bp) {
    if (!bp)
        return NULL;
    return object_new(&breakpoint_entry_class, bp, NULL);
}

// --- logpoint entry class ---------------------------------------------------

// The entry object's logpoint or watchpoint; never NULL (see bp_from)
static logpoint_t *lp_from(struct object *self) {
    return (logpoint_t *)object_data(self);
}

static DEF_GETTER(lpe_attr_addr) {
    logpoint_t *lp = lp_from(self);
    value_t v = val_uint(4, lp->addr);
    v.flags |= VFLAG_HEX;
    return v;
}
static DEF_GETTER(lpe_attr_end_addr) {
    logpoint_t *lp = lp_from(self);
    value_t v = val_uint(4, lp->end_addr);
    v.flags |= VFLAG_HEX;
    return v;
}
// The access modes of logpoints.add and watchpoints.add, and the entries'
// `access`, indexed by enum logpoint_kind (debug.h)
#define LP_MODE_COUNT 4
static const char *const lp_mode_values[LP_MODE_COUNT + 1] = {"pc", "write", "read", "rw", NULL};
// Access widths: index i is 1 << i bytes
#define LP_WIDTH_COUNT 3
static const char *const lp_width_values[LP_WIDTH_COUNT + 1] = {"b", "w", "l", NULL};

// The address range of a logpoints.add / watchpoints.add call: `addr`, the
// optional `end` (VK_NONE when not given) and the optional width (VK_NONE, or
// an index into lp_width_values).  With a width and no explicit end, the
// range widens to every access overlapping addr -- clamped at the top of
// the address space rather than wrapping -- and only then is the range
// checked, so an inverted range is always refused.  `who` prefixes errors.
static value_t parse_access_range(const char *who, const value_t *addr_v, const value_t *end_v, const value_t *width_v,
                                  bool widen, uint32_t *start, uint32_t *end, unsigned *size) {
    uint32_t addr = (uint32_t)addr_v->u;
    *size = (width_v->kind == VK_ENUM) ? 1u << width_v->enm.idx : 0;
    // The slot is VK_UINT, so validate_slot has already coerced anything the
    // caller passed; VK_NONE means it passed nothing.
    uint32_t last = (end_v->kind == VK_UINT) ? (uint32_t)end_v->u : addr;
    if (widen && *size > 0 && end_v->kind != VK_UINT)
        last = (addr > UINT32_MAX - (*size - 1)) ? UINT32_MAX : addr + *size - 1;
    // An inverted range could never fire
    if (last < addr)
        return val_err("%s: end must not be below addr", who);
    *start = addr;
    *end = last;
    return val_none();
}

static DEF_GETTER(lpe_attr_kind) {
    logpoint_t *lp = lp_from(self);
    // Indexed by enum logpoint_kind; an out-of-range kind is reported as
    // an error rather than shown as one of the known kinds.
    int idx = lp->kind;
    if (idx < 0 || idx >= LP_MODE_COUNT)
        return val_err("logpoint has unknown kind %d", idx);
    return val_enum(idx, lp_mode_values, LP_MODE_COUNT);
}
static const char *const lp_kind_values[4];

// The record kind (kind=): instant, state or counter
static DEF_GETTER(lpe_attr_record_kind) {
    logpoint_t *lp = lp_from(self);
    int idx = lp->ev_kind == LOG_STATE ? 1 : lp->ev_kind == LOG_COUNTER ? 2 : 0;
    return val_enum(idx, lp_kind_values, 3);
}
static DEF_GETTER(lpe_attr_level) {
    logpoint_t *lp = lp_from(self);
    return val_int(lp->level);
}
static DEF_GETTER(lpe_attr_name) {
    logpoint_t *lp = lp_from(self);
    return val_str(lp->name ? lp->name : "logpoint");
}
static DEF_GETTER(lpe_attr_message) {
    logpoint_t *lp = lp_from(self);
    const char *s = lp->message;
    return val_str(s ? s : "");
}
static DEF_GETTER(lpe_attr_hit_count) {
    logpoint_t *lp = lp_from(self);
    return val_uint(4, lp->hit_count);
}
static DEF_GETTER(lpe_attr_id) {
    logpoint_t *lp = lp_from(self);
    return val_int(lp->id);
}
static DEF_METHOD(lpe_method_remove) {
    logpoint_t *lp = lp_from(self);
    if (!lp)
        return val_err("logpoint already removed");
    debug_t *debug = system_debug();
    if (!debug)
        return val_err("debugger not initialised");
    int id = lp->id;
    if (!delete_logpoint_by_id(debug, id))
        return val_err("logpoint #%d not found", id);
    return val_none();
}

static const member_t lp_entry_members[] = {
    {.kind = MK_ATTR,
     .name = "addr",
     .doc = "First address of the watched range",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = lpe_attr_addr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "end_addr",
     .doc = "Last address of the watched range, inclusive; equals `addr` for a single address",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = lpe_attr_end_addr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "mode",
     .doc = "What triggers it (the mode= argument): \"pc\" on execution, or \"read\"/\"write\"/\"rw\" on a data "
            "access", .attr = {.type = VK_ENUM, .get = lpe_attr_kind, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "kind",
     .doc = "What its records are (the kind= argument): \"instant\", \"state\" or \"counter\"",
     .attr = {.type = VK_ENUM, .get = lpe_attr_record_kind, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "level",
     .doc = "Log level each fire is emitted at",
     .attr = {.type = VK_INT, .get = lpe_attr_level, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "name",
     .doc = "The records' event name (name=); \"logpoint\" when not given",
     .attr = {.type = VK_STRING, .get = lpe_attr_name, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "message",
     .doc = "Fire-time template; $value/$addr/$size bind per fire. Empty = the default one-line report",
     .attr = {.type = VK_STRING, .get = lpe_attr_message, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "hit_count",
     .doc = "Times this logpoint has fired since it was added",
     .attr = {.type = VK_UINT, .get = lpe_attr_hit_count, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Stable identifier; survives the removal of other logpoints (indices do not)",
     .attr = {.type = VK_INT, .get = lpe_attr_id, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "remove",
     .doc = "Remove this logpoint",
     .flags = 0,
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = lpe_method_remove}},
};

static const class_desc_t logpoint_entry_class = {
    .name = "logpoint",
    .members = lp_entry_members,
    .n_members = sizeof(lp_entry_members) / sizeof(lp_entry_members[0]),
};

static struct object *make_logpoint_object(logpoint_t *lp) {
    if (!lp)
        return NULL;
    return object_new(&logpoint_entry_class, lp, NULL);
}

// --- watchpoint entries -------------------------------------------------------
//
// A watchpoint is a stopping memory logpoint (struct logpoint, `stops`), so
// the entry shares the logpoint accessors; what differs is the surface: a
// `mode`, no message/level/category, and `enabled`.

static DEF_GETTER(wpe_attr_space) {
    logpoint_t *lp = lp_from(self);
    return val_enum((int)lp->space, debug_space_values, DEBUG_SPACE_COUNT);
}
static DEF_GETTER(wpe_attr_enabled) {
    logpoint_t *lp = lp_from(self);
    return val_bool(!lp->disabled);
}
// Write `enabled`: false keeps the watchpoint but stops it firing.
static DEF_SETTER(wpe_attr_enabled_set) {
    logpoint_t *lp = lp_from(self);
    lp->disabled = !val_as_bool(&in);
    value_free(&in);
    return val_none();
}

static const member_t wp_entry_members[] = {
    {.kind = MK_ATTR,
     .name = "addr",
     .doc = "First address of the watched range",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = lpe_attr_addr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "end_addr",
     .doc = "Last address of the watched range, inclusive; equals `addr` for a single address",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = lpe_attr_end_addr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "mode",
     .doc = "The access that stops the machine: \"read\", \"write\" or \"rw\"",
     .attr = {.type = VK_ENUM, .get = lpe_attr_kind, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "space",
     .doc = "\"logical\" or \"physical\" -- which address `addr` is in",
     .attr = {.type = VK_ENUM, .get = wpe_attr_space, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "enabled",
     .flags = 0,
     .doc = "False keeps the watchpoint listed but stops it firing",
     .attr = {.type = VK_BOOL, .get = wpe_attr_enabled, .set = wpe_attr_enabled_set}},
    {.kind = MK_ATTR,
     .name = "hit_count",
     .doc = "Times this watchpoint has fired since it was added",
     .attr = {.type = VK_UINT, .get = lpe_attr_hit_count, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Stable identifier; survives the removal of other watchpoints (indices do not)",
     .attr = {.type = VK_INT, .get = lpe_attr_id, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "remove",
     .doc = "Remove this watchpoint",
     .flags = 0,
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = lpe_method_remove}},
};

static const class_desc_t watchpoint_entry_class = {
    .name = "watchpoint",
    .members = wp_entry_members,
    .n_members = sizeof(wp_entry_members) / sizeof(wp_entry_members[0]),
};

static struct object *make_watchpoint_object(logpoint_t *lp) {
    if (!lp)
        return NULL;
    return object_new(&watchpoint_entry_class, lp, NULL);
}

// --- collection objects -----------------------------------------------------
//
// `debug.breakpoints` is a real object_t* attached to `debug` at
// debug_init time. Its instance_data is the debug_t* itself, so a
// single helper recovers it whether you're holding the debug node
// or one of its collection children. The collection class declares:
//   - method members (add, clear) for the legacy mutation API;
//   - one indexed MK_CHILD member that exposes per-entry objects, so
//     `debug.breakpoints.0` and `[0]` both resolve via the integer-
//     segment rule in node_child (object.c).

static debug_t *debug_from(struct object *self) {
    return (debug_t *)object_data(self);
}

// Forward-declared because the indexed-child member descriptors below
// need it but the entry classes are already defined above.
static struct object *bp_entries_get(struct object *self, int index);
static int bp_entries_next(struct object *self, int prev_index);
static struct object *lp_entries_get(struct object *self, int index);
static int lp_entries_next(struct object *self, int prev_index);

static struct object *bp_entries_get(struct object *self, int index) {
    debug_t *debug = debug_from(self);
    breakpoint_t *bp = debug ? bp_list_by_id(debug->breakpoints, index, DP_ANY) : NULL;
    return bp ? bp->entry_object : NULL;
}
static int bp_entries_next(struct object *self, int prev_index) {
    debug_t *debug = debug_from(self);
    return debug ? bp_list_next_id(debug->breakpoints, prev_index, DP_ANY) : -1;
}

// The non-stopping entries only: a watchpoint's id is no logpoint child
static struct object *lp_entries_get(struct object *self, int index) {
    debug_t *debug = debug_from(self);
    logpoint_t *lp = debug ? lp_list_by_id(debug->logpoints, index, false) : NULL;
    return lp ? lp->entry_object : NULL;
}
static int lp_entries_next(struct object *self, int prev_index) {
    debug_t *debug = debug_from(self);
    return debug ? lp_list_next_id(debug->logpoints, prev_index, false) : -1;
}

static DEF_METHOD(bp_method_add) {
    debug_t *debug = debug_from(self);
    if (!debug)
        return val_err("debugger not initialised");
    uint64_t addr = argv[0].u;
    // Optional `space` (3rd arg): "logical" (default) or "physical".
    // Physical-space breakpoints are only meaningful on the 68030 with
    // the MMU active; on the Plus the two address spaces coincide.
    //
    // Read the enum index, not `.s`: on a VK_ENUM the string pointer shares
    // storage with `enm`, so the old `argv[2].s && *argv[2].s` test
    // dereferenced an index as a pointer.
    addr_space_t space =
        (argc >= 3 && argv[2].kind == VK_ENUM && argv[2].enm.idx == 1) ? ADDR_SPACE_PHYSICAL : ADDR_SPACE_LOGICAL;
    // A condition that does not parse is refused before anything is added
    // (it used to be stored and then read as true at every hit).
    const char *cond = (argc >= 2 && argv[1].kind == VK_STRING && argv[1].s && *argv[1].s) ? argv[1].s : NULL;
    if (cond) {
        value_t err = check_breakpoint_condition(cond);
        if (val_is_error(&err))
            return err;
    }
    // One breakpoint per (address, space): a second add returns the existing
    // entry (a new condition, if given, replaces its old one) instead of
    // stacking a duplicate that would fire twice and need removing twice.
    breakpoint_t *bp = debug->breakpoints;
    while (bp && !(bp->addr == (uint32_t)addr && bp->space == space))
        bp = bp->next;
    if (!bp)
        bp = add_breakpoint(debug, (uint32_t)addr, space);
    if (!bp)
        return val_err("breakpoints.add: allocation failed");
    if (cond)
        breakpoint_set_condition(bp, cond);
    return val_obj(bp->entry_object);
}

static DEF_METHOD(bp_method_clear) {
    debug_t *debug = debug_from(self);
    if (!debug)
        return val_err("debugger not initialised");
    delete_all_breakpoints(debug);
    return val_none();
}

static DEF_METHOD(lp_method_clear) {
    debug_t *debug = debug_from(self);
    if (!debug)
        return val_err("debugger not initialised");
    delete_all_logpoints(debug);
    return val_none();
}

// `debug.logpoints.add` — typed named-argument surface:
//   debug.logpoints.add addr=0x16A width=l mode=write level=5
//       message="Ticks pc=${machine.cpu.pc:08x} val=${$value:08x}"
// `message` is a template slot: stored raw, evaluated per fire
// with `$value`/`$addr`/`$size` bindings in scope. Returns the created
// entry object, like breakpoints.add.
static DEF_METHOD(lp_method_add) {
    debug_t *debug = debug_from(self);
    if (!debug)
        return val_err("debugger not initialised");

    // argv: 0 addr, 1 mode, 2 width, 3 end, 4 message, 5 level,
    //       6 name, 7 value, 8 space, ... (lp_add_args)
    int kind = (argv[1].kind == VK_ENUM) ? argv[1].enm.idx : LP_KIND_PC;

    // Memory logpoints with a width and no explicit range widen to cover
    // every access overlapping the address.
    uint32_t addr = 0, end_addr = 0;
    unsigned size = 0;
    value_t bad =
        parse_access_range("logpoints.add", &argv[0], &argv[3], &argv[2], kind != LP_KIND_PC, &addr, &end_addr, &size);
    if (val_is_error(&bad))
        return bad;

    const char *message = (argc > 4 && argv[4].kind == VK_STRING && argv[4].s && argv[4].s[0]) ? argv[4].s : NULL;

    // A hit is one record per event: level 3 unless given (0 would read as an error)
    int level = 3;
    if (argc > 5) {
        bool ok = false;
        int64_t lv = val_as_i64(&argv[5], &ok);
        if (ok)
            level = (int)lv;
        if (level < 0 || level > LOG_LEVEL_ALL)
            return val_err("logpoints.add: level must be 0..%d", LOG_LEVEL_ALL);
    }

    const char *name = (argc > 6 && argv[6].kind == VK_STRING && argv[6].s && argv[6].s[0]) ? argv[6].s : NULL;

    // kind=: how a view draws the records (instant, state, counter); field=:
    // the field holding a state's or counter's value
    int ev_kind = LOG_INSTANT;
    if (argc > 9 && argv[9].kind == VK_ENUM)
        ev_kind = argv[9].enm.idx == 1 ? LOG_STATE : argv[9].enm.idx == 2 ? LOG_COUNTER : LOG_INSTANT;
    const char *value_field =
        (argc > 10 && argv[10].kind == VK_STRING && argv[10].s && argv[10].s[0]) ? argv[10].s : NULL;
    if (ev_kind != LOG_INSTANT && !value_field)
        return val_err("logpoints.add: kind=state and kind=counter need field= (the field holding the value)");
    uint32_t sample = 0;
    if (argc > 12 && argv[12].kind == VK_UINT) {
        if (argv[12].u < 1)
            return val_err("logpoints.add: sample must be >= 1 (record every Nth hit)");
        sample = (uint32_t)argv[12].u;
    }
    bool call = argc > 13 && argv[13].kind == VK_BOOL && argv[13].b;
    if (call && kind != LP_KIND_PC)
        return val_err("logpoints.add: call=true is for pc logpoints");
    if (call && ev_kind != LOG_INSTANT)
        return val_err("logpoints.add: a call span has no kind=");

    bool have_value_filter = false;
    uint32_t value_filter = 0;
    if (argc > 7 && argv[7].kind == VK_UINT) {
        have_value_filter = true;
        value_filter = (uint32_t)argv[7].u;
    }
    if (have_value_filter && kind == LP_KIND_PC)
        return val_err("logpoints.add: value filter is only supported on memory logpoints");

    // The slot is VK_ENUM against debug_space_values, so the index is the
    // answer -- validate_slot rejected anything that is not in the table.
    addr_space_t space =
        (argc > 8 && argv[8].kind == VK_ENUM && argv[8].enm.idx == 1) ? ADDR_SPACE_PHYSICAL : ADDR_SPACE_LOGICAL;

    // fields=: a map of name -> fire-time template
    const value_t *fields = (argc > 11 && argv[11].kind == VK_MAP) ? &argv[11] : NULL;
    if (fields && fields->map.len > LP_USER_FIELDS_MAX)
        return val_err("logpoints.add: at most %d fields", LP_USER_FIELDS_MAX);
    for (size_t i = 0; fields && i < fields->map.len; i++) {
        const char *k = fields->map.entries[i].key;
        static const char *const reserved[] = {"access", "addr", "value", "size", "pc", "message"};
        for (size_t r = 0; r < sizeof reserved / sizeof reserved[0]; r++)
            if (strcmp(k, reserved[r]) == 0)
                return val_err("logpoints.add: field '%s' is one every logpoint record has", k);
        if (fields->map.entries[i].val.kind != VK_STRING)
            return val_err("logpoints.add: field '%s' must be a template string", k);
    }
    // The templates compile now, so a broken one is refused here rather than
    // recorded as its error at every hit (what fails only when it runs --
    // a nil index -- still reads as "error: ..." in its field)
    if (message) {
        value_t why = gs_lua_template_check(message);
        if (why.kind == VK_ERROR) {
            value_t r = val_err("logpoints.add: message= does not compile: %s", why.err ? why.err : "?");
            value_free(&why);
            return r;
        }
    }
    for (size_t i = 0; fields && i < fields->map.len; i++) {
        value_t why = gs_lua_template_check(fields->map.entries[i].val.s ? fields->map.entries[i].val.s : "");
        if (why.kind == VK_ERROR) {
            value_t r = val_err("logpoints.add: field '%s' does not compile: %s", fields->map.entries[i].key,
                                why.err ? why.err : "?");
            value_free(&why);
            return r;
        }
    }
    // field= names one of the record's fields: an intrinsic one (the message,
    // when there is one: kind=state field=message), or one of fields=
    if (value_field) {
        static const char *const intrinsic[] = {"addr", "value", "size", "pc"};
        bool found = message && strcmp(value_field, "message") == 0;
        for (size_t r = 0; r < sizeof intrinsic / sizeof intrinsic[0] && !found; r++)
            found = strcmp(value_field, intrinsic[r]) == 0;
        for (size_t i = 0; fields && i < fields->map.len && !found; i++)
            found = strcmp(value_field, fields->map.entries[i].key) == 0;
        if (!found)
            return val_err("logpoints.add: field='%s' is not one of the logpoint's fields", value_field);
    }

    logpoint_t *lp;
    if (kind == LP_KIND_PC)
        lp = set_logpoint(debug, addr, end_addr, level);
    else
        lp = set_memory_logpoint(debug, addr, end_addr, space, kind, level);
    if (!lp)
        return val_err("logpoints.add: allocation failed");
    if (message)
        lp->message = strdup(message);
    lp->name = name ? strdup(name) : NULL;
    lp->ev_kind = ev_kind;
    lp->value_field = value_field ? strdup(value_field) : NULL;
    lp->sample = sample;
    lp->call = call;
    for (size_t i = 0; fields && i < fields->map.len; i++) {
        lp->user_names[lp->n_user] = strdup(fields->map.entries[i].key);
        lp->user_tmpls[lp->n_user] = strdup(fields->map.entries[i].val.s ? fields->map.entries[i].val.s : "");
        lp->n_user++;
    }
    if (!lp_build_event(lp)) {
        delete_logpoint_by_id(debug, lp->id);
        return val_err("logpoints.add: allocation failed");
    }
    if (have_value_filter) {
        lp->value_filter_active = true;
        lp->value_filter = value_filter;
    }
    return val_obj(lp->entry_object);
}

// "logical" — the default for every space= argument below.
static const value_t def_space_logical = {
    .kind = VK_ENUM, .enm = {.idx = 0, .table = debug_space_values, .n_table = DEBUG_SPACE_COUNT}
};

static const arg_decl_t bp_add_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "Address to stop at"},
    {.name = "condition",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Expression; the breakpoint fires only when it is true"},
    {.name = "space",
     .kind = VK_ENUM,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .enum_values = debug_space_values,
     .default_value = &def_space_logical,
     .doc = "Address space"},
};

static const char *const lp_kind_values[4] = {"instant", "state", "counter", NULL};

static const value_t lp_def_mode = {
    .kind = VK_ENUM, .enm = {.idx = LP_KIND_PC, .table = lp_mode_values, .n_table = LP_MODE_COUNT}
};
static const value_t lp_def_level = {.kind = VK_INT, .i = 3};

static const arg_decl_t lp_add_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "address (or range start)"},
    {.name = "mode",
     .kind = VK_ENUM,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .enum_values = lp_mode_values,
     .default_value = &lp_def_mode,
     .doc = "pc, read, write, or rw"},
    {.name = "width",
     .kind = VK_ENUM,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .enum_values = lp_width_values,
     .doc = "access width for memory modes: b, w, or l"},
    {.name = "end",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .presentation_flags = VFLAG_HEX,
     .doc = "range end address, inclusive"},
    {.name = "message",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_TEMPLATE,
     .doc = "fire-time template; $value/$addr/$size bind per fire.  A whole \"...\" literal stays a template in "
            "call form too (message=\"pc=${machine.cpu.pc}\"); a message built by an expression (\"a\" + \"b\") is "
            "evaluated once, when added"},
    {.name = "level",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &lp_def_level,
     .doc = "the level of its records"},
    {.name = "name",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "the records' event name, which names its lane (copland_task)",
     .default_doc = "logpoint"},
    {.name = "value",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .presentation_flags = VFLAG_HEX,
     .doc = "only fire when the accessed value matches (memory modes)"},
    {.name = "space",
     .kind = VK_ENUM,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .enum_values = debug_space_values,
     .default_value = &def_space_logical,
     .doc = "\"logical\" or \"physical\""},
    {.name = "kind",
     .kind = VK_ENUM,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .enum_values = lp_kind_values,
     .doc = "how a view draws the records: instant (a mark), state (holds until the next), counter (a graph)",
     .default_doc = "instant"},
    {.name = "field",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "kind=state/counter: the field holding the value (a fields= name, value, or message when message= "
            "is given)"},
    {.name = "fields",
     .kind = VK_MAP,
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_TEMPLATE,
     .doc = "named fields, each a fire-time template: fields={task=\"${...}\"}"},
    {.name = "sample",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "record every Nth hit only, N >= 1 (hit_count still counts all)"},
    {.name = "call",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "pc logpoint at a function's entry: also record its return, as a span (call latency)"},
};

static const collection_desc_t bp_collection_entries = {
    .entry = &breakpoint_entry_class, .by_index = {.get = bp_entries_get, .next = bp_entries_next}
};

static const member_t bp_collection_members[] = {
    {.kind = MK_METHOD,
     .name = "add",
     .examples = EXAMPLES("machine.debug.breakpoints.add 0x408986",
     "machine.debug.breakpoints.add 0x408986 \"$d0 == 0\" physical"),
     .doc = "Add a breakpoint; adding an address that already has one returns that entry. space=physical stops on a "
            "physical address (through the 68030 PMMU)", .method =
         {.result_doc = "the breakpoint entry", METHOD_ARGS(bp_add_args), .result = VK_OBJECT, .fn = bp_method_add}},
    {.kind = MK_METHOD,
     .name = "clear",
     .examples = EXAMPLES("machine.debug.breakpoints.clear"),
     .doc = "Remove every breakpoint",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = bp_method_clear}},
    // `list` retired: read `entries` — the REPL renders
    // an object list as a table.
    OBJ_ENTRIES(&bp_collection_entries, NULL),
};

static const class_desc_t bp_collection_class = {
    .name = "breakpoints",
    .doc = "PC breakpoints: add and clear; entries by id",
    .members = bp_collection_members,
    .n_members = sizeof(bp_collection_members) / sizeof(bp_collection_members[0]),
};

static const collection_desc_t lp_collection_entries = {
    .entry = &logpoint_entry_class, .by_index = {.get = lp_entries_get, .next = lp_entries_next}
};

static const member_t lp_collection_members[] = {
    {.kind = MK_METHOD,
     .name = "add",
     .examples = EXAMPLES("machine.debug.logpoints.add 0x40800000 message=\"reached\"",
     "machine.debug.logpoints.add 0x16a mode=write width=l message=\"Ticks=${$value:08x}\""),
     .doc = "Install a logpoint: emit a record (class logpoint) when the PC reaches addr, or when memory in [addr, "
            "end] is accessed, without stopping; message and fields are templates filled in at each fire", .method =
         {.result_doc = "the logpoint entry", METHOD_ARGS(lp_add_args), .result = VK_OBJECT, .fn = lp_method_add}},
    {.kind = MK_METHOD,
     .name = "clear",
     .examples = EXAMPLES("machine.debug.logpoints.clear"),
     .doc = "Remove every logpoint",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = lp_method_clear}},
    // `list` retired: read `entries`.
    OBJ_ENTRIES(&lp_collection_entries, NULL),
};

static const class_desc_t lp_collection_class = {
    .name = "logpoints",
    .doc = "Logpoints: records (class logpoint) emitted when the PC reaches an address or memory is accessed, "
           "without stopping",
    .members = lp_collection_members,
    .n_members = sizeof(lp_collection_members) / sizeof(lp_collection_members[0]),
};

// --- debug.watchpoints ---------------------------------------------------------
//
// A watchpoint is a memory logpoint that stops the machine (#180): the same
// access hook and page refcounts, the same list, its own collection.  Only
// the stopping entries answer here, and debug.logpoints never lists them.

static struct object *wp_entries_get(struct object *self, int index) {
    debug_t *debug = debug_from(self);
    logpoint_t *lp = debug ? lp_list_by_id(debug->logpoints, index, true) : NULL;
    return lp ? lp->entry_object : NULL;
}
static int wp_entries_next(struct object *self, int prev_index) {
    debug_t *debug = debug_from(self);
    return debug ? lp_list_next_id(debug->logpoints, prev_index, true) : -1;
}

// `debug.watchpoints.add addr=0x16A mode=write width=l` -- stops the machine
// after the instruction that makes a matching access.  Returns the entry.
static DEF_METHOD(wp_method_add) {
    debug_t *debug = debug_from(self);
    if (!debug)
        return val_err("debugger not initialised");

    // argv: 0 addr, 1 mode, 2 width, 3 end, 4 space (wp_add_args)
    int kind = (argv[1].kind == VK_ENUM) ? argv[1].enm.idx : LP_KIND_WRITE;
    // A watchpoint watches memory: the shared mode table's "pc" is refused
    if (kind == LP_KIND_PC)
        return val_err("watchpoints.add: mode must be read, write, or rw");

    // A width and no explicit range widen to every access overlapping the
    // address, as logpoints.add does.
    uint32_t addr = 0, end_addr = 0;
    unsigned size = 0;
    value_t bad = parse_access_range("watchpoints.add", &argv[0], &argv[3], &argv[2], true, &addr, &end_addr, &size);
    if (val_is_error(&bad))
        return bad;

    addr_space_t space =
        (argc > 4 && argv[4].kind == VK_ENUM && argv[4].enm.idx == 1) ? ADDR_SPACE_PHYSICAL : ADDR_SPACE_LOGICAL;

    // The hit is printed, not logged: a watchpoint has no event
    logpoint_t *lp = install_memory_logpoint(debug, addr, end_addr, space, kind, 0, true);
    if (!lp)
        return val_err("watchpoints.add: allocation failed");
    return val_obj(lp->entry_object);
}

static DEF_METHOD(wp_method_clear) {
    debug_t *debug = debug_from(self);
    if (!debug)
        return val_err("debugger not initialised");
    delete_all_watchpoints(debug);
    return val_none();
}

static const value_t wp_def_mode = {
    .kind = VK_ENUM, .enm = {.idx = LP_KIND_WRITE, .table = lp_mode_values, .n_table = LP_MODE_COUNT}
};

static const arg_decl_t wp_add_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "address (or range start)"},
    {.name = "mode",
     .kind = VK_ENUM,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .enum_values = lp_mode_values,
     .default_value = &wp_def_mode,
     .doc = "write, read, or rw"},
    {.name = "width",
     .kind = VK_ENUM,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .enum_values = lp_width_values,
     .doc = "b, w, or l: widen to every access overlapping addr"},
    {.name = "end",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .presentation_flags = VFLAG_HEX,
     .doc = "range end, inclusive"},
    {.name = "space",
     .kind = VK_ENUM,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .enum_values = debug_space_values,
     .default_value = &def_space_logical,
     .doc = "\"logical\" or \"physical\""},
};

static const collection_desc_t wp_collection_entries = {
    .entry = &watchpoint_entry_class, .by_index = {.get = wp_entries_get, .next = wp_entries_next}
};

static const member_t wp_collection_members[] = {
    {.kind = MK_METHOD,
     .name = "add",
     .examples =
         EXAMPLES("machine.debug.watchpoints.add 0x16a", "machine.debug.watchpoints.add 0x400 mode=rw end=0x4ff"),
     .doc = "Install a watchpoint: stop the machine after an instruction that accesses the address or range",
     .method =
         {.result_doc = "the watchpoint entry", METHOD_ARGS(wp_add_args), .result = VK_OBJECT, .fn = wp_method_add}},
    {.kind = MK_METHOD,
     .name = "clear",
     .examples = EXAMPLES("machine.debug.watchpoints.clear"),
     .doc = "Remove every watchpoint",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = wp_method_clear}},
    OBJ_ENTRIES(&wp_collection_entries, NULL),
};

static const class_desc_t wp_collection_class = {
    .name = "watchpoints",
    .doc = "Watchpoints: stop when a memory range is read or written",
    .members = wp_collection_members,
    .n_members = sizeof(wp_collection_members) / sizeof(wp_collection_members[0]),
};

// `debug.exceptions([filter])` — dump the always-on 256-entry exception ring.
// filter=0 prints everything; filter=1 skips routine traps (A/F-line, TRAP #N,
// IRQ autovectors, trace) so fatal exceptions (bus error/addr error/illegal/
// privilege) stand out.
static const value_t k_int0 = {.kind = VK_INT, .i = 0};
static const arg_decl_t debug_exceptions_args[] = {
    {.name = "filter",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &k_int0,
     .doc = "0 = print all; 1 = filter out routine traps/IRQs"},
};
static DEF_METHOD(debug_method_exceptions) {
    int filter = (argc >= 1) ? (int)argv[0].i : 0;
    debug_exc_trace_dump(filter);
    return val_none();
}

// `debug.disasm([addr], [count])` — disassemble forward.
//   debug.disasm                    PC, 16 instructions
//   debug.disasm <count>            PC, <count> instructions
//   debug.disasm <addr> <count>     <addr>, <count> instructions
// Lives under debug.* (not cpu.*) because it's a pure observation
// operation: same family as debug.breakpoints, debug.logpoints,
// debug.mac.* — debugger affordances that *use* the CPU's encoding
// knowledge but aren't themselves part of running the CPU.
// Prints `count` disassembled instructions to the output sink (one line each)
// and returns VK_BOOL so `${debug.disasm(5)}` is a truthy single-token
// predicate for shell-script asserts. The web2 UI does NOT consume
// this method's return value — it pulls a structured snapshot via
// `debug.frame` instead — so this can keep the historical
// printf-+-val_bool shape that scripts depend on.
static DEF_METHOD(debug_method_disasm) {
    const cpu_debug_if_t *dif = system_cpu_debug_if();
    if (!dif)
        return val_err("debug.disasm: CPU not initialised");

    // Either slot may be absent (VK_NONE), so read by kind rather than argc:
    // `disasm(20)` is a count, `disasm(0x400000, 20)` is address + count, and
    // `disasm(count=20)` -- which used to fail with "missing argument
    // 'addr_or_count'" -- is a count from the PC.
    uint32_t addr = dif->get_pc(dif->ctx);
    int64_t count = 16;
    bool have_first = argc >= 1 && argv[0].kind == VK_INT;
    bool have_second = argc >= 2 && argv[1].kind == VK_INT;
    if (have_first && have_second) {
        addr = (uint32_t)argv[0].i;
        count = argv[1].i;
    } else if (have_first) {
        count = argv[0].i;
    } else if (have_second) {
        count = argv[1].i;
    }
    if (count <= 0)
        count = 16;
    if (count > 256)
        count = 256;

    // On a Lisa, `context` reads the instruction stream through that
    // context's segments (debug_view_begin).
    int prev_view;
    value_t err;
    if (!debug_view_begin(argc, argv, 2, false, &prev_view, &err))
        return err;
    char buf[160];
    for (int i = 0; i < (int)count; i++) {
        int instr_len = debugger_disasm(buf, sizeof(buf), addr); // returns bytes
        out_printf("%s\n", buf);
        addr += (uint32_t)instr_len;
    }
    debug_view_end(prev_view);
    return val_none();
}

static const arg_decl_t debug_disasm_args[] = {
    {.name = "addr_or_count",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Alone: the instruction count, from the PC (16 when omitted). Followed by count: the start address"},
    {.name = "count",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Number of instructions, when the first argument is an address"},
    {.name = "context",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Lisa only: read the code through this MMU context's segments (0-3; 0 is the operating system's)",
     .default_doc = "the CPU's current context"},
};

// Choose where a disassembly window starts so that `before` rows precede
// the PC and one row lands exactly on it.  68K instructions are 2-20 bytes,
// so decoding forward from an arbitrary earlier address can step over the
// PC; this tries even start offsets behind the PC and keeps the first that
// re-synchronises on it after exactly `before` instructions (else the one
// with the most rows that still lands on it, else the PC itself).  On PPC
// every instruction is 4 bytes and the first aligned candidate wins.
static uint32_t frame_anchor(const cpu_debug_if_t *dif, uint32_t pc, int before) {
    char buf[128];
    uint32_t span = (uint32_t)before * 20; // the farthest start tried
    if (span == 0)
        return pc;
    // Instruction lengths by even offset behind the PC, each decoded at most
    // once (0: not yet): every candidate start walks the same addresses, so
    // memoising turns before^2 decodes into at most span / 2.
    uint8_t *len = (uint8_t *)calloc(span / 2 + 1, 1);
    uint32_t best = pc;
    int best_rows = 0;
    for (uint32_t back = 2; back <= span; back += 2) {
        uint32_t pos = pc - back;
        int rows = 0;
        while (pos < pc && rows <= before) {
            uint32_t slot = (pc - pos) / 2;
            int n = len ? len[slot] : 0;
            if (!n) {
                n = dif->disasm(dif->ctx, pos, buf, sizeof(buf));
                n = n > 0 ? n : 2;
                if (len && (pc - pos) % 2 == 0)
                    len[slot] = (uint8_t)n;
            }
            pos += (uint32_t)n;
            rows++;
        }
        if (pos != pc || rows > before)
            continue; // stepped over the PC, or too far back
        if (rows == before) {
            best = pc - back; // exactly `before` rows of context
            break;
        }
        if (rows > best_rows) {
            best_rows = rows;
            best = pc - back;
        }
    }
    free(len);
    return best;
}

bool debug_parse_space(int argc, const value_t *argv, int idx, bool *physical) {
    *physical = false;
    if (argc <= idx || argv[idx].kind == VK_NONE)
        return true; // omitted: logical
    if (argv[idx].kind == VK_ENUM) {
        *physical = argv[idx].enm.idx == 1;
        return true;
    }
    if (argv[idx].kind != VK_STRING || !argv[idx].s)
        return false;
    if (strcmp(argv[idx].s, "logical") == 0)
        return true;
    if (strcmp(argv[idx].s, "physical") == 0) {
        *physical = true;
        return true;
    }
    return false;
}

bool debug_view_begin(int argc, const value_t *argv, int idx, bool physical, int *prev, value_t *err) {
    const mem_translate_if_t *xif = memory_translate_if();
    *prev = MEM_VIEW_CPU;
    int ctx = MEM_VIEW_CPU;
    if (argc > idx && argv[idx].kind != VK_NONE) {
        if (argv[idx].kind != VK_UINT && argv[idx].kind != VK_INT) {
            *err = val_err("context must be a number, 0-3");
            return false;
        }
        if (!xif || !xif->debug_view) {
            *err = val_err("context: only the Lisa's segment MMU has contexts");
            return false;
        }
        if (argv[idx].u > 3) {
            *err = val_err("context must be 0-3 (0 is the operating system's)");
            return false;
        }
        if (physical) {
            *err = val_err("a physical read takes no context");
            return false;
        }
        ctx = (int)argv[idx].u;
    }
    if (xif && xif->debug_view)
        *prev = xif->debug_view(xif->ctx, physical ? MEM_VIEW_PHYSICAL : ctx);
    return true;
}

void debug_view_end(int prev) {
    const mem_translate_if_t *xif = memory_translate_if();
    if (xif && xif->debug_view)
        xif->debug_view(xif->ctx, prev);
}

// The frame of one CPU-like core -- `debug.frame`, `machine.cpu.frame` and
// an auxiliary core's `frame` (machine.dsp) all answer this, so the Debug
// view renders any of them with one component.  Bundles the register file,
// a disassembly window and per-row translation into one map, one bridge
// round-trip.  Everything architecture-specific comes from the core's
// cpu_debug_if_t (its register names, its FPU, its instruction-side
// translation), so it works unchanged on a 68000, a 68030/040, a PowerPC
// 601/604 and the DSP3210; before, debug.frame read the 68K cpu_t and failed
// on every PowerPC machine, and the DSP had no frame at all.
//
// Output (a VK_MAP):
//   {
//     "arch": "m68k" | "ppc" | "dsp3210",
//     "pc":   <int>,
//     "regs": { name: <int>, ... },     // the core's own names: d0..a7/pc/sr/usp/ssp,
//                                       // r0..r31/pc/lr/ctr/cr/xer/msr/srr0/srr1[/mq],
//                                       // or the DSP's r1..r22/pc/ps/emr/pcw/dauc/ctr
//     "rows": [ { "addr", "phys" (int|null), "valid", "mnem", "ops" }, ... ],
//     "fpu":  { ... }                   // only when the core has one:
//                                       // 68K {fp:[{hex,val}]x8, fpcr, fpsr, fpiar}
//                                       // PPC {fpr:[{hex,val}]x32, fpscr}
//                                       // DSP {a:[{hex,val}]x4} (the DAU accumulators)
//   }
//
// With no `addr`, the window starts at the PC, or `before` instructions
// ahead of it (re-synchronised so a row always lands on the PC).  Use named
// arguments from JS: a single positional argument is `addr`, not `count`.
// Address values are plain integers so the JS side needs no conversion.
value_t debug_frame_build(const cpu_debug_if_t *dif, const char *who, int argc, const value_t *argv) {
    if (!dif || !dif->get_pc || !dif->regs || !dif->disasm)
        return val_err("%s: CPU not initialised", who);

    uint32_t pc = dif->get_pc(dif->ctx);
    bool have_addr = argc >= 1 && argv[0].kind == VK_INT;
    int64_t count = (argc >= 2 && argv[1].kind == VK_INT) ? argv[1].i : 32;
    int64_t before = (argc >= 3 && argv[2].kind == VK_INT) ? argv[2].i : 0;
    if (count <= 0)
        count = 32;
    if (count > 256)
        count = 256;
    if (before < 0)
        before = 0;
    if (before >= count)
        before = count - 1;
    uint32_t addr = have_addr ? (uint32_t)argv[0].i : (before ? frame_anchor(dif, pc, (int)before) : pc);

    value_map_builder_t *b = val_map_new();
    val_map_put(b, "arch", val_str(dif->arch ? dif->arch : "unknown"));
    val_map_put(b, "pc", val_int((int64_t)pc));

    value_map_builder_t *regs = val_map_new();
    dif->regs(dif->ctx, regs);
    val_map_put(b, "regs", val_map_finish(regs));

    // Disasm rows + per-row translation, instruction side (the IBATs on PPC);
    // a core with no translation at all addresses physical memory directly.
    uint32_t (*xlate)(void *, uint32_t, bool *) = dif->translate_code ? dif->translate_code : dif->translate;
    value_t *rows = NULL;
    size_t n_rows = 0, cap_rows = 0;
    char buf[128], mnem[100], ops[100];
    for (int i = 0; i < (int)count; i++) {
        value_map_builder_t *row = val_map_new();
        val_map_put(row, "addr", val_int((int64_t)addr));
        bool valid = true;
        uint32_t phys = xlate ? xlate(dif->ctx, addr, &valid) : addr;
        val_map_put(row, "phys", valid ? val_int((int64_t)phys) : val_none());
        val_map_put(row, "valid", val_bool(valid));
        buf[0] = '\0';
        int n = dif->disasm(dif->ctx, addr, buf, sizeof(buf)); // bytes consumed
        split_disasm(buf, mnem, sizeof(mnem), ops, sizeof(ops));
        val_map_put(row, "mnem", val_str(mnem));
        val_map_put(row, "ops", val_str(ops));
        val_list_push(&rows, &n_rows, &cap_rows, val_map_finish(row));
        addr += (uint32_t)(n > 0 ? n : 2);
    }
    val_map_put(b, "rows", val_list(rows, n_rows));

    // FPU block — only when the core has one.
    if (dif->fpu) {
        value_map_builder_t *fb = val_map_new();
        if (dif->fpu(dif->ctx, fb))
            val_map_put(b, "fpu", val_map_finish(fb));
        else {
            value_t unused = val_map_finish(fb);
            value_free(&unused);
        }
    }

    return val_map_finish(b);
}

// `debug.frame([addr], [count], [before])` — the main CPU's frame; the same
// as `machine.cpu.frame`, kept under debug for the tools that call it.
static DEF_METHOD(debug_method_frame) {
    return debug_frame_build(system_cpu_debug_if(), "debug.frame", argc, argv);
}

// The frame's default row count.
static const value_t k_frame_count32 = {.kind = VK_INT, .i = 32};

const arg_decl_t debug_frame_args[DEBUG_FRAME_NARGS] = {
    {.name = "addr",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Start address",
     .default_doc = "the PC"                                   },
    {.name = "count",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &k_frame_count32,
     .doc = "Number of rows"                                   },
    {.name = "before",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &k_int0,
     .doc = "Rows to show ahead of the PC when addr is omitted"},
};

// `debug.step([n])` — single-step n instructions (default 1) and stop.
// Wraps the scheduler's run-N-then-stop pattern in one call so debug
// scripts don't have to chain `scheduler.run(n)` + `scheduler.stop`.
static DEF_METHOD(debug_method_step) {
    int64_t count = (argc >= 1) ? argv[0].i : 1;
    if (count <= 0)
        return val_err("debug.step: count must be positive");
    scheduler_t *s = system_scheduler();
    if (!s)
        return val_err("debug.step: scheduler not initialised");
    // Arm the same instruction budget `scheduler.run N` does and drive it
    // through scheduler_run_frame -- the loop the headless pump runs -- so
    // stepped time pulses VBL and consumes frame_cycles_left exactly as
    // running does.  It used to call scheduler_run_instructions, which
    // advanced cpu_cycles with the VBL line dead: N stepped instructions did
    // not match N run ones.  Still synchronous, so `while cond { debug.step 1 }`
    // works in the browser terminal too, where nothing pumps between
    // statements; returning at once would need an asynchronous step, which
    // does not exist yet.
    if (!scheduler_run_with_budget(s, (uint64_t)count))
        return val_err("debug.step: instruction count too large");
    while (scheduler_is_running(s))
        scheduler_run_frame(s, platform_pacing());
    return val_none();
}

static const value_t k_int1 = {.kind = VK_INT, .i = 1};
static const arg_decl_t debug_step_args[] = {
    {.name = "count",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &k_int1,
     .doc = "Number of instructions"},
};

static const member_t debug_members[] = {
    {.kind = MK_METHOD,
     .name = "disasm",
     .examples = EXAMPLES("machine.debug.disasm", "machine.debug.disasm 8", "machine.debug.disasm 0x40800000 20",
     "machine.debug.disasm 0x20000 8 context=1"),
     .doc = "Disassemble forward from the PC, or from an address",
     .method = {METHOD_ARGS(debug_disasm_args), .result = VK_NONE, .fn = debug_method_disasm}},
    {.kind = MK_METHOD,
     .name = "frame",
     .examples = EXAMPLES("machine.debug.frame", "machine.debug.frame count=8 before=3"),
     .doc = "The CPU's debug frame: registers, disassembly, per-row translation (= machine.cpu.frame)",
     .method =
         {.result_doc =
              "{arch, pc, regs, rows, fpu?}: registers, and a disassembly row per instruction with its translation",
          .args = debug_frame_args,
          .nargs = DEBUG_FRAME_NARGS,
          .result = VK_MAP,
          .fn = debug_method_frame}},
    {.kind = MK_METHOD,
     .name = "step",
     .examples = EXAMPLES("machine.debug.step", "machine.debug.step 100"),
     .doc = "Run count instructions and stop, through the frame loop exactly as scheduler.run does (VBL and timers "
            "keep running)", .method = {METHOD_ARGS(debug_step_args), .result = VK_NONE, .fn = debug_method_step}},
    {.kind = MK_METHOD,
     .name = "exceptions",
     .examples = EXAMPLES("machine.debug.exceptions", "machine.debug.exceptions 1"),
     .doc = "Dump the always-on 256-entry exception trace ring",
     .method = {METHOD_ARGS(debug_exceptions_args), .result = VK_NONE, .fn = debug_method_exceptions}},
};

static const class_desc_t debug_class = {
    .name = "debug",
    .members = debug_members,
    .n_members = sizeof(debug_members) / sizeof(debug_members[0]),
    .doc = "Debugger: stepping, breakpoints, logpoints, watchpoints and memory search",
};

// === debug.mac.globals — Mac low-memory globals access ======================
//
// `mac_global_vars[]` (defined in mac_globals_data.c) names several hundred fixed
// addresses in the Mac low-memory area, each with a size (1/2/4/N) and
// a description. Rather than auto-expand into one attribute each, we
// expose them through a small method surface:
//
//   debug.mac.globals.read(name)        — read by name; returns uint
//                                          for size 1/2/4, bytes for N
//   debug.mac.globals.write(name, val)  — write a 1/2/4-byte global
//   debug.mac.globals.address(name)     — return the static address
//   debug.mac.globals.list()            — list of known names
//
// Lookup is a binary search over a name index (mac_global_find,
// mac_globals_data.c).

// debug.mac.mode: whether the Macintosh views (trap names, low-memory
// globals) apply.  "auto" decides per machine (debug_mac_world).
static const char *const mac_mode_names[] = {"auto", "on", "off", NULL};
enum { MAC_MODE_AUTO, MAC_MODE_ON, MAC_MODE_OFF, MAC_MODE_COUNT };

// The running machine's debug.mac.mode (auto with no machine)
static int mac_mode(void) {
    debug_t *debug = system_debug();
    return debug ? debug->mac_mode : MAC_MODE_AUTO;
}

// The emulator's g_debug_mac_world_fn (debug_mac.h).
static bool debug_mac_world(void) {
    if (mac_mode() != MAC_MODE_AUTO)
        return mac_mode() == MAC_MODE_ON;
    const mem_translate_if_t *xif = memory_translate_if();
    return !(xif && xif->mac_world) || xif->mac_world(xif->ctx);
}

// Mac OS's low-memory globals and vector debug_mac_os_running reads
// (ROMBase: the base of the ROM the system runs from; SysZone: the system
// heap's zone; ApplZone: the application heap's zone, above the system heap)
#define MAC_ROMBASE    mac_global_addr(MG_ROM_BASE)
#define MAC_SYSZONE    mac_global_addr(MG_SYS_ZONE)
#define MAC_APPLZONE   mac_global_addr(MG_APPL_ZONE)
#define MAC_LINEA_VECT 0x0028u // the line-A (A-trap) exception vector (VBR 0)

// Whether the guest is running the Macintosh Operating System now (debug.h).
// A Macintosh model is not enough: before Mac OS has started (the ROM's
// tests) and under another system (A/UX, Xenix, the Lisa Office System) the
// low-memory globals hold nothing of Mac OS's.  Two tests:
//  - Mac OS sets ROMBase to the ROM it runs from, and a Macintosh ROM begins
//    with its checksum, so the longword at ROMBase is the machine ROM's first
//    (seen on the Plus, SE/30, Quadra 700 and Power Macintosh 6100).
//  - On a 68K the line-A vector leads to Mac OS's trap dispatcher: in the ROM,
//    or (System 7 on the SE/30) in the system heap, between SysZone and
//    ApplZone.  A/UX keeps Mac OS's page 0 from the boot, ROMBase included,
//    but takes the vector for its kernel, with both zones -1.  A PowerPC
//    dispatches A-traps in its 68K emulator, so only the first test applies.
// A Lisa runs Mac OS only under MacWorks, from a RAM copy of a Macintosh ROM:
// its MMU answers (mem_translate_if_t.mac_world, lisa_mmu_runs_macworks).
bool debug_mac_os_running(void) {
    if (mac_mode() != MAC_MODE_AUTO)
        return mac_mode() == MAC_MODE_ON;
    const mem_translate_if_t *xif = memory_translate_if();
    if (xif && xif->mac_world)
        return xif->mac_world(xif->ctx);
    memory_map_t *mem = system_memory();
    const uint8_t *rom = mem ? memory_rom_bytes(mem) : NULL;
    if (!rom || memory_rom_size(mem) < 4)
        return false;
    // The ROM's checksum, its first longword (big-endian)
    uint32_t sum = (uint32_t)rom[0] << 24 | (uint32_t)rom[1] << 16 | (uint32_t)rom[2] << 8 | rom[3];
    uint32_t base = mac_read32(MAC_ROMBASE);
    // 0 is no ROMBase: at reset the ROM overlay answers at address 0
    if (base == 0 || memory_debug_read_uint32(base) != sum)
        return false;
    config_t *m = system_running();
    if (m && m->ppc)
        return true;
    // 24-bit pointers may carry flags in their high byte
    uint32_t mask = base < 0x01000000u ? 0x00FFFFFFu : 0xFFFFFFFFu;
    uint32_t line_a = mac_read32(MAC_LINEA_VECT) & mask;
    uint32_t sys_zone = mac_read32(MAC_SYSZONE) & mask;
    uint32_t appl_zone = mac_read32(MAC_APPLZONE) & mask;
    bool in_rom = line_a - (base & mask) < memory_rom_size(mem); // the ROM's dispatcher
    bool in_sys_heap = sys_zone < appl_zone && line_a >= sys_zone && line_a < appl_zone; // a patched one
    return in_rom || in_sys_heap;
}

// The guest's cursor while Mac OS runs (debug.h)
bool debug_mac_cursor(int *x, int *y) {
    if (!system_memory() || !debug_mac_os_running())
        return false;
    uint32_t addr = debug_mac_lookup_global_address("MTemp");
    if (!addr)
        return false;
    // A Point is {v, h}
    *y = (int16_t)mac_read16(addr);
    *x = (int16_t)mac_read16(addr + 2);
    return true;
}

// The refusal every debug.mac method gives where the Macintosh views do
// not apply.
static value_t mac_not_here(const char *who) {
    return val_err("%s: this machine is not running the Macintosh system (a Lisa runs Macintosh software only under "
                   "MacWorks), so Macintosh traps and globals do not apply; debug.mac.mode = \"on\" forces them",
                   who);
}

static DEF_GETTER(mac_attr_mode_get) {
    return val_enum(((debug_t *)object_data(self))->mac_mode, mac_mode_names, MAC_MODE_COUNT);
}

static DEF_SETTER(mac_attr_mode_set) {
    if (in.kind != VK_ENUM || in.enm.idx < 0 || in.enm.idx >= MAC_MODE_COUNT) {
        value_free(&in);
        return val_err("debug.mac.mode: expected auto, on or off");
    }
    ((debug_t *)object_data(self))->mac_mode = in.enm.idx;
    value_free(&in);
    return val_none();
}

static DEF_GETTER(mac_attr_active_get) {
    return val_bool(debug_mac_world());
}

static DEF_GETTER(mac_attr_os_get) {
    return val_bool(debug_mac_os_running());
}

static DEF_METHOD(method_mac_globals_read) {
    if (!debug_mac_world())
        return mac_not_here("debug.mac.globals.read");
    const mac_global_info_t *g = mac_global_find(argv[0].s);
    if (!g)
        return val_err("debug.mac.globals.read: unknown global '%s'", argv[0].s);
    // Globals live in the mac world's logical space (identity on 68K
    // machines; the user-data view on PDM — debug_mac_xlate).
    uint32_t addr = g->address;
    int sz = g->size;
    switch (sz) {
    case 1: {
        value_t v = val_uint(1, mac_read8(addr));
        v.flags |= VFLAG_HEX;
        return v;
    }
    case 2: {
        value_t v = val_uint(2, mac_read16(addr));
        v.flags |= VFLAG_HEX;
        return v;
    }
    case 4: {
        value_t v = val_uint(4, mac_read32(addr));
        v.flags |= VFLAG_HEX;
        return v;
    }
    default: {
        // Wider entries (KeyMap 16, EventQueue 10, FileVars 184, …) come
        // back as a byte buffer; the method's result slot is declared
        // VK_ANY precisely so this branch is legal (issue #106).
        uint8_t buf[256];
        if (sz <= 0)
            return val_err("debug.mac.globals.read: '%s' is a region marker with no size — "
                           "use debug.mac.globals.address(\"%s\") and read memory directly",
                           argv[0].s, argv[0].s);
        if (sz > (int)sizeof(buf))
            return val_err("debug.mac.globals.read: '%s' is %d bytes (max %zu)", argv[0].s, sz, sizeof(buf));
        for (int i = 0; i < sz; i++)
            buf[i] = mac_read8(addr + (uint32_t)i);
        return val_bytes(buf, (size_t)sz);
    }
    }
}

static DEF_METHOD(method_mac_globals_write) {
    if (!debug_mac_world())
        return mac_not_here("debug.mac.globals.write");
    const mac_global_info_t *g = mac_global_find(argv[0].s);
    if (!g)
        return val_err("debug.mac.globals.write: unknown global '%s'", argv[0].s);
    uint64_t v = argv[1].u;
    uint32_t addr = g->address;
    int sz = g->size;
    // The side-effect-free debug path on every machine, as read uses: a
    // debugger write must not take the guest's bus-error path, fire
    // logpoints or charge I/O time (and on a mac-world-translated machine
    // the resolved address is physical anyway)
    switch (sz) {
    case 1:
        mac_write8(addr, (uint8_t)v);
        break;
    case 2:
        mac_write16(addr, (uint16_t)v);
        break;
    case 4:
        mac_write32(addr, (uint32_t)v);
        break;
    default:
        return val_err("debug.mac.globals.write: '%s' is %d bytes (only 1/2/4 supported)", argv[0].s, sz);
    }
    return val_none();
}

static DEF_METHOD(method_mac_globals_address) {
    if (!debug_mac_world())
        return mac_not_here("debug.mac.globals.address");
    const mac_global_info_t *g = mac_global_find(argv[0].s);
    if (!g)
        return val_err("debug.mac.globals.address: unknown global '%s'", argv[0].s);
    value_t v = val_uint(4, g->address);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_METHOD(method_mac_globals_list) {
    // Build a deduplicated list of names in table order (the table has a
    // few historical duplicates such as TimeSCSIDB): an entry is listed when
    // it is the one its name resolves to, i.e. its name's first entry.
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    for (size_t i = 0; i < mac_global_vars_count; i++) {
        const char *nm = mac_global_vars[i].name;
        if (mac_global_find(nm) != &mac_global_vars[i])
            continue;
        if (!val_list_push(&items, &len, &cap, val_str(nm))) {
            value_t partial = val_list(items, len);
            value_free(&partial);
            return val_err("debug.mac.globals.list: out of memory");
        }
    }
    return val_list(items, len);
}

static const arg_decl_t mac_globals_name_arg[] = {
    {.name = "name", .kind = VK_STRING, .doc = "Mac low-memory global symbol (e.g. \"Ticks\")"},
};
static const arg_decl_t mac_globals_write_args[] = {
    {.name = "name", .kind = VK_STRING, .doc = "Mac low-memory global symbol"},
    {.name = "value", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "value to write"},
};

static const member_t debug_mac_globals_members[] = {
    {.kind = MK_METHOD,
     .name = "read",
     .examples = EXAMPLES("machine.debug.mac.globals.read \"Ticks\"", "machine.debug.mac.globals.read \"KeyMap\""),
     .doc = "Read a Mac low-memory global by name",
     // VK_ANY, not VK_UINT: the result kind follows the entry's width — the
     // globals wider than 4 bytes read as VK_BYTES.
     .method = {.result_doc = "a hex uint for a 1-, 2- or 4-byte global; bytes for a wider one",
                METHOD_ARGS(mac_globals_name_arg),
                .result = VK_ANY,
                .fn = method_mac_globals_read}},
    {.kind = MK_METHOD,
     .name = "write",
     .examples = EXAMPLES("machine.debug.mac.globals.write \"CrsrNew\" 1"),
     .doc = "Write a 1/2/4-byte Mac low-memory global by name",
     .method = {METHOD_ARGS(mac_globals_write_args), .result = VK_NONE, .fn = method_mac_globals_write}},
    {.kind = MK_METHOD,
     .name = "address",
     .examples = EXAMPLES("machine.debug.mac.globals.address \"Ticks\""),
     .doc = "Return the address of a named Mac low-memory global",
     .method = {METHOD_ARGS(mac_globals_name_arg), .result = VK_UINT, .fn = method_mac_globals_address}},
    {.kind = MK_METHOD,
     .name = "list",
     .examples = EXAMPLES("machine.debug.mac.globals.list"),
     .doc = "List all known Mac low-memory global names",
     .method = {.result_doc = "the global names, as strings",
                .args = NULL,
                .nargs = 0,
                .result = VK_LIST,
                .fn = method_mac_globals_list}},
};

static const class_desc_t debug_mac_globals_class = {
    .name = "globals",
    .doc = "Classic Mac OS low-memory globals by name",
    .members = debug_mac_globals_members,
    .n_members = sizeof(debug_mac_globals_members) / sizeof(debug_mac_globals_members[0]),
};

// === debug.mac — Mac-specific debugging utilities ===========================
//
// Holds `globals` as a child and exposes lookups for atrap names. More
// Mac-specific facets (process info, target backtrace, …) belong here
// in time; for now this covers the typed-bridge needs.

static DEF_METHOD(method_mac_atrap) {
    if (!debug_mac_world())
        return mac_not_here("debug.mac.atrap");
    char buf[8];
    return val_str(debug_mac_atrap_name((uint16_t)argv[0].u, buf, sizeof(buf)));
}

static const arg_decl_t mac_atrap_args[] = {
    {.name = "opcode", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "A-trap opcode (e.g. 0xA86E)"},
};

static const member_t debug_mac_members[] = {
    {.kind = MK_ATTR,
     .name = "mode",
     .doc = "Whether the Macintosh views (trap names here and in the disassembly, low-memory globals) apply: auto "
            "(every Macintosh, and a Lisa only while it runs MacWorks), on or off", .attr = {.type = VK_ENUM, .enum_values = mac_mode_names, .get = mac_attr_mode_get, .set = mac_attr_mode_set}},
    {.kind = MK_ATTR,
     .name = "active",
     .doc = "True when the Macintosh views apply to this machine now (debug.mac.mode decides)",
     .attr = {.type = VK_BOOL, .get = mac_attr_active_get, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "os",
     .doc = "True while the guest runs the Macintosh Operating System (ROMBase points at the machine's ROM and, on a "
            "68K, the A-trap vector at Mac OS's dispatcher; on a Lisa, MacWorks): the machine watch's Mac OS detectors "
            "apply only then", .attr = {.type = VK_BOOL, .get = mac_attr_os_get, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "atrap",
     .examples = EXAMPLES("machine.debug.mac.atrap 0xa9a0"),
     .doc = "Resolve an A-trap opcode to its symbolic name",
     .method = {.result_doc = "the trap name, e.g. \"_GetResource\"",
                METHOD_ARGS(mac_atrap_args),
                .result = VK_STRING,
                .fn = method_mac_atrap}},
};

static const class_desc_t debug_mac_class = {
    .name = "mac",
    .doc = "Classic Mac OS helpers: low-memory globals and A-trap names",
    .members = debug_mac_members,
    .n_members = sizeof(debug_mac_members) / sizeof(debug_mac_members[0]),
};

// --- screen ---------------------------------------------------------------
//
// machine.screen: the display the user sees, one per machine, with the
// machine as its data and no saved state.  Each method reads the display
// the machine's monitor is on (system_display_of) and delegates to the
// framebuffer logic in this module; the geometry is the display's own, read
// through `source`.

struct screen {
    struct config *cfg; // the machine whose display this is
    struct object *node; // machine.screen
    uint64_t frames; // frame-units completed since the machine was built
};

// A frame-unit completed: the screen is the one just before the next retrace
LOG_EVENT_EX(frame_ev, screen, 3, "frame", LOG_INSTANT, (.doc = "A frame-unit ran to completion"), "frame {n}",
             F_U64(n))

void screen_frame_done(void) {
    config_t *cfg = system_running();
    screen_t *sc = cfg ? cfg->screen : NULL;
    if (!sc)
        return;
    sc->frames++;
    log_event(&frame_ev, sc->node, (unsigned long long)sc->frames);
}

// The display the machine's screen shows, its pixels made current; NULL
// when the monitor is on no display.
static const display_t *screen_display(struct object *self) {
    const screen_t *sc = object_data(self);
    return sc ? system_display_synced_of(sc->cfg) : NULL;
}

static DEF_METHOD(screen_method_save) {
    const char *path = argv[0].s;
    if (!*path)
        return val_err("screen.save: empty path");
    if (!path_has_ext(path, ".png"))
        return val_err("screen.save: path must end in .png (got '%s')", path);
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.save: framebuffer not available");
    if (save_framebuffer_as_png(d, path) < 0)
        return val_err("screen.save: failed to save '%s'", path);
    return val_none();
}

// `screen.match(reference)` — bitwise compare the framebuffer against
// a reference PNG.  A mismatch is a HARD failure: returns val_err so
// the path-form dispatcher (and hence the headless script runner)
// propagates non-zero out, failing the integration test.  Use
// `screen.match_or_save` for the non-fatal diagnostic flow.
// Parse the optional exclude rectangles shared by `screen.match` and
// `screen.matches`: the reference alone (whole-screen compare) or the
// reference plus up to SCREEN_MAX_EXCLUDE_RECTS complete (top, left, bottom,
// right) quads — reject anything in between.  Writes them into `rect`
// (4 ints each); returns the count, or -1 with *err_out set.
#define SCREEN_MAX_EXCLUDE_RECTS 3
static int screen_parse_exclude_rects(const char *who, const display_t *d, int argc, const value_t *argv,
                                      int rect[SCREEN_MAX_EXCLUDE_RECTS * 4], value_t *err_out) {
    if ((argc - 1) % 4 != 0 || (argc - 1) / 4 > SCREEN_MAX_EXCLUDE_RECTS) {
        *err_out = val_err("%s: expected (reference) or (reference, top, left, bottom, right) with up to %d "
                           "rectangles",
                           who, SCREEN_MAX_EXCLUDE_RECTS);
        return -1;
    }
    int n = (argc - 1) / 4;
    for (int r = 0; r < n; r++) {
        int base = 1 + r * 4;
        int top = (int)argv[base].i, left = (int)argv[base + 1].i;
        int bottom = (int)argv[base + 2].i, right = (int)argv[base + 3].i;
        if (top < 0 || left < 0 || bottom <= top || right <= left || bottom > (int)d->height || right > (int)d->width) {
            *err_out = val_err("%s: invalid exclude region %d for (0,0)-(%u,%u)", who, r + 1, d->width, d->height);
            return -1;
        }
        rect[r * 4] = top;
        rect[r * 4 + 1] = left;
        rect[r * 4 + 2] = bottom;
        rect[r * 4 + 3] = right;
    }
    return n;
}

static DEF_METHOD(screen_method_match) {
    const char *ref = argv[0].s;
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.match: framebuffer not available");
    int rect[SCREEN_MAX_EXCLUDE_RECTS * 4];
    value_t err = val_none();
    int n_rects = screen_parse_exclude_rects("screen.match", d, argc, argv, rect, &err);
    if (n_rects < 0)
        return err;
    int result = match_framebuffer_with_png(d, ref, n_rects ? rect : NULL, n_rects);
    if (result < 0) {
        out_printf("MATCH FAILED: Error loading reference image '%s'.\n", ref);
        return val_err("screen.match: cannot load reference '%s'", ref);
    }
    if (result == 0) {
        out_printf("MATCH OK: Screen matches '%s'.\n", ref);
        return val_bool(true);
    }
    out_printf("MATCH FAILED: Screen does not match '%s'.\n", ref);
    return val_err("screen.match: screen does not match '%s'", ref);
}

// `screen.matches(reference[, top, left, bottom, right])` — the non-fatal
// twin of `screen.match`: same comparison (including the optional exclude
// rectangle), VK_BOOL result, no abort, no diff artifacts, and no per-call
// output (it is a polling primitive — wait_match() in the integration
// library calls it every few million cycles).  An unreadable reference is
// still a hard error: polling against a missing golden would spin to the
// ceiling and report a timeout instead of the actual mistake.
static DEF_METHOD(screen_method_matches) {
    const char *ref = argv[0].s;
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.matches: framebuffer not available");
    int rect[SCREEN_MAX_EXCLUDE_RECTS * 4];
    value_t err = val_none();
    int n_rects = screen_parse_exclude_rects("screen.matches", d, argc, argv, rect, &err);
    if (n_rects < 0)
        return err;
    int result = match_framebuffer_with_png(d, ref, n_rects ? rect : NULL, n_rects);
    if (result < 0)
        return val_err("screen.matches: cannot load reference '%s'", ref);
    return val_bool(result == 0);
}

static DEF_METHOD(screen_method_match_or_save) {
    const char *ref = argv[0].s;
    const char *actual = (argc >= 2 && argv[1].s && *argv[1].s) ? argv[1].s : NULL;
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.match_or_save: framebuffer not available");
    int result = match_framebuffer_with_png(d, ref, NULL, 0);
    if (result < 0) {
        out_printf("MATCH FAILED: Error loading reference image.\n");
        if (actual)
            save_framebuffer_as_png(d, actual);
        return val_bool(false);
    }
    if (result == 0) {
        out_printf("MATCH OK: Screen matches '%s'.\n", ref);
        return val_bool(true);
    }
    if (actual) {
        save_framebuffer_as_png(d, actual);
        out_printf("MATCH FAILED: Screen does not match '%s'. Saved actual to '%s'.\n", ref, actual);
    } else {
        out_printf("MATCH FAILED: Screen does not match '%s'.\n", ref);
    }
    return val_bool(false);
}

static DEF_METHOD(screen_method_checksum) {
    const display_t *d = screen_display(self);
    if (!d || !d->bits)
        return val_err("screen.checksum: framebuffer not available");
    if (argc == 0)
        return val_uint(4, framebuffer_checksum(d)); // unsigned: no sign-extension of bit 31
    if (argc < 4)
        return val_err("screen.checksum: expected (top, left, bottom, right) or no args");
    int64_t t = argv[0].i, l = argv[1].i, b = argv[2].i, r = argv[3].i;
    if (t < 0 || l < 0 || b <= t || r <= l || b > (int64_t)d->height || r > (int64_t)d->width)
        return val_err("screen.checksum: invalid region bounds (0,0)-(%u,%u)", d->width, d->height);
    return val_uint(4, framebuffer_region_checksum(d, (int)t, (int)l, (int)b, (int)r));
}

// `machine.screen.source` — an attribute whose value is a reference to the
// `framebuffer` view of the selected display (the one system_display
// returns: a connected card, else the built-in video), which prints as its
// canonical path.  The geometry is that object's (`source.width`,
// `.height`, `.depth`, `.stride`, `.format`, `.par_w`, `.par_h`): the
// screen has no second name for it.  Re-resolved on each read, so a card
// swap or a machine teardown can never leave it dangling.  None when no
// display has the monitor.
typedef struct {
    const display_t *want;
    struct object *found;
} screen_source_find_t;

static bool screen_source_visit(struct object *o, const member_t *via, const char *path, bool basic, bool first,
                                void *ud) {
    (void)via, (void)path, (void)basic, (void)first;
    screen_source_find_t *f = ud;
    if (f->found)
        return false;
    if (object_class(o) == &display_fb_class && display_fb_object_display(o) == f->want) {
        f->found = o;
        return false;
    }
    return true;
}

static DEF_GETTER(screen_attr_source) {
    const screen_t *sc = object_data(self);
    screen_source_find_t f = {.want = sc ? system_display_of(sc->cfg) : NULL, .found = NULL};
    if (!f.want)
        return val_none();
    const object_visitor_t v = {.object = screen_source_visit};
    object_walk(machine_object(), &v, &f);
    return f.found ? val_obj(f.found) : val_none();
}

static const arg_decl_t screen_save_args[] = {
    {.name = "path", .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = "Output PNG path (must end in .png)"},
};
// The four grouped, optional edges of one exclude region: `sfx` suffixes the
// names ("", "2", "3"), `lead` starts the docs ("Exclude", "Second exclude")
#define EXCLUDE_RECT_ARGS(sfx, lead)                                                                                   \
    {.name = "top" sfx,                                                                                                \
     .kind = VK_INT,                                                                                                   \
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,                                                           \
     .doc = lead "-region top edge"},                                                                                  \
        {.name = "left" sfx,                                                                                           \
         .kind = VK_INT,                                                                                               \
         .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,                                                       \
         .doc = lead "-region left edge"},                                                                             \
        {.name = "bottom" sfx,                                                                                         \
         .kind = VK_INT,                                                                                               \
         .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,                                                       \
         .doc = lead "-region bottom edge"},                                                                           \
    {                                                                                                                  \
        .name = "right" sfx, .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,                   \
        .doc = lead "-region right edge"                                                                               \
    }

// screen.match and screen.matches: a reference PNG and up to three exclude
// regions (one table: the two methods take the same arguments)
static const arg_decl_t screen_match_args[] = {
    {.name = "reference", .kind = VK_STRING, .doc = "Reference PNG path"},
    EXCLUDE_RECT_ARGS("", "Exclude"),
    EXCLUDE_RECT_ARGS("2", "Second exclude"),
    EXCLUDE_RECT_ARGS("3", "Third exclude"),
};
static const arg_decl_t screen_match_or_save_args[] = {
    {.name = "reference", .kind = VK_STRING, .doc = "Reference PNG path"},
    {.name = "actual",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Path to write current screen on miss"},
};
static const arg_decl_t screen_checksum_args[] = {
    {.name = "top",    .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED, .doc = "Region top edge" },
    {.name = "left",   .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED, .doc = "Region left edge"},
    {.name = "bottom",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,
     .doc = "Region bottom edge"                                                                                        },
    {.name = "right",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL | OBJ_ARG_GROUPED,
     .doc = "Region right edge"                                                                                         },
};
static const member_t screen_members[] = {
    {.kind = MK_ATTR,
     .name = "source",
     .doc = "The selected display's framebuffer (an object reference): its width, height, depth, stride, format, "
            "par_w and par_h", .attr = {.type = VK_OBJECT,
              .validation_flags = OBJ_ARG_NONE_OK,
              .presentation_flags = VFLAG_VOLATILE,
              .get = screen_attr_source,
              .set = NULL}},
    {.kind = MK_METHOD,
     .name = "save",
     .doc = "Save the current framebuffer to a PNG file",
     .method = {METHOD_ARGS(screen_save_args), .result = VK_NONE, .fn = screen_method_save}},
    {.kind = MK_METHOD,
     .name = "match",
     .flags = M_CAT_ADVANCED,
     .doc = "Compare the framebuffer against a reference PNG (true if identical); optional "
            "(top, left, bottom, right) excludes a region from the compare", .method = {METHOD_ARGS(screen_match_args), .result = VK_BOOL, .fn = screen_method_match}},
    {.kind = MK_METHOD,
     .name = "matches",
     .flags = M_CAT_ADVANCED,
     .doc = "Non-fatal `match`: true/false without aborting, artifacts, or output (polling primitive); optional "
            "(top, left, bottom, right) excludes a region from the compare", .method = {METHOD_ARGS(screen_match_args), .result = VK_BOOL, .fn = screen_method_matches}},
    {.kind = MK_METHOD,
     .name = "match_or_save",
     .flags = M_CAT_ADVANCED,
     .doc = "Like `match`, but also write the current screen to `actual` on mismatch",
     .method = {METHOD_ARGS(screen_match_or_save_args), .result = VK_BOOL, .fn = screen_method_match_or_save}},
    {.kind = MK_METHOD,
     .name = "checksum",
     .flags = M_CAT_ADVANCED,
     .doc = "Polynomial hash of the framebuffer (full screen or top/left/bottom/right region)",
     .method = {METHOD_ARGS(screen_checksum_args), .result = VK_UINT, .fn = screen_method_checksum}},
};

static const class_desc_t screen_class = {
    .name = "screen",
    .members = screen_members,
    .n_members = sizeof(screen_members) / sizeof(screen_members[0]),
    .doc = "The machine's display",
};

// === Per-machine lifecycle ==================================================

screen_t *screen_init(struct config *cfg) {
    screen_t *sc = calloc(1, sizeof *sc);
    if (!sc)
        return NULL;
    sc->cfg = cfg;
    sc->node = object_attach_new(machine_object(), &screen_class, sc, "screen", "Screen", OBJ_ORDER_SCREEN);
    return sc;
}

void screen_delete(screen_t *sc) {
    if (!sc)
        return;
    object_destroy(&sc->node);
    free(sc);
}
