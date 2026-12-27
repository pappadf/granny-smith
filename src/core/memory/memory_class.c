// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// memory_class.c
// Object-model glue for the memory map: the machine.memory node (sizes,
// slow-path diagnostics, read_cstring / dump / translate) and its peek and
// poke children.  Kept out of memory.c so the page table and its slow paths
// sit in a TU of their own; everything here goes through the public memory
// API and the fast-path aliases.

#include "memory_class.h"
#include "description.h"

#include "addr_format.h"
#include "cpu.h"
#include "debug.h"
#include "debug_cpu.h" // debug_cpu_is_supervisor: the privilege a debug translation uses
#include "log.h"
#include "memory.h"
#include "object.h"
#include "object_order.h"
#include "out.h"
#include "system.h"
#include "system_internal.h" // config_t: the machine a build constructs into
#include "value.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(memory);

// instance_data on the memory node is the memory_map_t* itself.
// Lifetime is tied to memory_map_init / memory_map_delete.

static DEF_GETTER(attr_mem_ram_size) {
    memory_map_t *mem = (memory_map_t *)object_data(self);
    return val_uint(4, memory_ram_size(mem));
}

static DEF_GETTER(attr_mem_rom_size) {
    memory_map_t *mem = (memory_map_t *)object_data(self);
    return val_uint(4, memory_rom_size(mem));
}

// === memory.read_cstring ====================================================
//
// Read a NUL-terminated string from guest memory at addr, escaping
// non-printable bytes. Used to migrate the legacy `$str.<src>`
// vocabulary onto the unified ${...} interpolator.

static DEF_METHOD(method_mem_read_cstring) {
    uint32_t addr = (uint32_t)argv[0].u;
    int max_chars = 96;
    if (argc >= 2) {
        int64_t mc = argv[1].i;
        if (mc > 0 && mc <= 4096)
            max_chars = (int)mc;
    }
    // Worst case: every byte escaped (4 chars) plus two quotes and the NUL.
    // Sized to the request on the heap rather than a fixed 8 KB stack buffer
    // that truncated a fully-escaped 4096-char read.
    size_t buf_size = (size_t)max_chars * 4 + 3;
    char *buf = (char *)malloc(buf_size);
    if (!buf)
        return val_err("memory.read_cstring: out of memory");
    size_t out = 0;
    buf[out++] = '"';
    for (int i = 0; i < max_chars; i++) {
        uint8_t b = memory_debug_read_uint8(addr + (uint32_t)i);
        if (b == 0)
            break;
        if (b >= 0x20 && b <= 0x7E) {
            buf[out++] = (char)b;
        } else {
            int n = snprintf(buf + out, buf_size - out, "\\x%02X", b);
            if (n < 0)
                break;
            out += (size_t)n;
        }
    }
    buf[out++] = '"';
    buf[out] = '\0';
    value_t v = val_str(buf);
    free(buf);
    return v;
}

static const value_t mem_def_max_chars = {.kind = VK_INT, .i = 96};
static const arg_decl_t mem_read_cstring_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "guest memory address"},
    {.name = "max_chars",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &mem_def_max_chars,
     .doc = "max chars to read (1..4096)"},
};

static uint8_t peek_byte_in_space(uint32_t addr, bool physical);

// `memory.dump(addr, [count], [space], [context])` — hex-dump `count` bytes from `addr`.
// Replaces the legacy gdb-style `x` / `examine` command. `addr` accepts an
// integer or a string (alias / register name / expression resolved by the
// rich-parser). Output goes to stdout in the legacy `x` layout; the method
// returns true on dispatch success.
static DEF_METHOD(method_mem_dump) {
    // addr is VK_ANY-kind: an integer, or a string symbol/alias the
    // address parser resolves (parse_address handles $hex / 0x / symbol).
    uint32_t addr = 0;
    bool addr_ok = false;
    uint64_t addr_u = val_as_u64(&argv[0], &addr_ok);
    if (addr_ok) {
        addr = (uint32_t)addr_u;
    } else if (argv[0].kind == VK_STRING && argv[0].s) {
        addr_space_t sp;
        if (!parse_address(argv[0].s, &addr, &sp))
            return val_err("memory.dump: cannot resolve address '%s'", argv[0].s);
    } else {
        return val_err("memory.dump: addr must be an integer or a symbol name");
    }

    uint32_t nbytes = 64;
    if (argc >= 2 && argv[1].kind != VK_NONE) {
        int64_t count = argv[1].i;
        if (count <= 0)
            return val_err("memory.dump: byte count must be > 0");
        nbytes = (uint32_t)count;
    }
    if (nbytes > 512)
        nbytes = 512;
    // `space` omitted keeps the historical read; given, it means the same on
    // every architecture (peek_byte_in_space).  `context` is the Lisa's.
    bool have_space = argc >= 3 && argv[2].kind == VK_ENUM;
    bool physical;
    if (!debug_parse_space(argc, argv, 2, &physical))
        return val_err("memory.dump: space must be \"logical\" or \"physical\"");
    int prev_view;
    value_t err;
    if (!debug_view_begin(argc, argv, 3, physical, &prev_view, &err))
        return err;

    // Classic hex + ASCII layout, 16 bytes per row. Uses the
    // side-effect-free debug read so a dump across unmapped pages can't
    // latch a spurious guest bus error.
    for (uint32_t i = 0; i < nbytes; i += 16) {
        out_printf("$%08X  ", addr + i);
        uint8_t row[16];
        for (uint32_t j = 0; j < 16 && i + j < nbytes; j++) // one read per byte: device registers may count reads
            row[j] = have_space ? peek_byte_in_space(addr + i + j, physical) : memory_debug_read_uint8(addr + i + j);
        for (uint32_t j = 0; j < 16; j++) {
            if (i + j < nbytes)
                out_printf("%02x ", row[j]);
            else
                out_printf("   ");
        }
        out_printf(" ");
        for (uint32_t j = 0; j < 16; j++) {
            if (i + j < nbytes) {
                uint8_t byte = row[j];
                out_printf("%c", (byte >= 0x20 && byte <= 0x7e) ? byte : '.');
            }
        }
        out_printf("\n");
    }
    debug_view_end(prev_view);
    return val_none();
}

static const value_t mem_def_dump_count = {.kind = VK_INT, .i = 64};
static const arg_decl_t mem_dump_args[] = {
    {.name = "addr",
     .kind = VK_ANY,
     .validation_flags = OBJ_ARG_POLY,
     .doc = "guest memory address: an integer, or a symbol / alias name"},
    {.name = "count",
     .kind = VK_INT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &mem_def_dump_count,
     .doc = "byte count (max 512)"},
    {.name = "space",
     .kind = VK_ENUM,
     .enum_values = debug_space_values,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "\"logical\" (through the CPU's translation) or \"physical\" (on the Lisa: main memory)",
     .default_doc = "68K logical, PowerPC physical"},
    {.name = "context",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Lisa only: read through this MMU context's segments (0-3; 0 is the operating system's)",
     .default_doc = "the CPU's current context"},
};

// `memory.translate(addr)` — report the debug-path translation of a logical
// address: MMU enabled state, supervisor/user walk results (validity +
// physical address), and the page-table backing of the physical page.
// Diagnostic aid for when memory.peek/find results look wrong: the debug
// read path is only trustworthy where this reports a valid mapping.
// What backs a physical page, for memory.translate: host memory ("ram/rom"),
// a split page that reads one host page and writes another ("split": the ROM
// overlay), a device, or nothing.
static const char *page_backing(const page_entry_t *pe) {
    if (!pe)
        return "unmapped";
    if (pe->host_rd && pe->host_wr && pe->host_rd != pe->host_wr)
        return "split";
    if (pe->host_rd || pe->host_wr)
        return "ram/rom";
    return pe->dev ? "device" : "unmapped";
}

static DEF_METHOD(method_mem_translate) {
    uint32_t addr = (uint32_t)argv[0].u & g_address_mask;
    char buf[256];
    // An MMU that always translates, with no paging switch (the PowerPC MMU,
    // the Lisa's segment MMU): its answer in the CPU's current state.  This
    // used to report "mmu=off" and the address itself.
    const mem_translate_if_t *xif = memory_translate_if();
    if (xif && !xif->paging_on) {
        uint32_t pa = addr;
        bool ok = memory_translate(addr, debug_cpu_is_supervisor(), false, &pa, NULL);
        const cpu_debug_if_t *dif = system_cpu_debug_if();
        snprintf(buf, sizeof(buf), "mmu=%s phys=0x%08x %s (machine.cpu.mmu.translate gives the typed form)",
                 dif && dif->arch ? dif->arch : "cpu", pa, ok ? "valid" : "INVALID");
        return val_str(buf);
    }
    if (!memory_paging_on()) {
        uint32_t page = addr >> MEM_PAGE_SHIFT;
        const char *backing = "unmapped";
        backing = page_backing(memory_phys_page(page));
        snprintf(buf, sizeof(buf), "mmu=off phys=0x%08x backing=%s", addr, backing);
        return val_str(buf);
    }
    uint32_t pa_s = 0, pa_u = 0;
    bool ok_s = memory_translate(addr, true, false, &pa_s, NULL);
    bool ok_u = memory_translate(addr, false, false, &pa_u, NULL);
    const char *backing_s = "unmapped";
    uint32_t page_s = pa_s >> MEM_PAGE_SHIFT;
    if (ok_s)
        backing_s = page_backing(memory_phys_page(page_s));
    snprintf(buf, sizeof(buf), "mmu=on super=%s phys_s=0x%08x user=%s phys_u=0x%08x backing_s=%s",
             ok_s ? "valid" : "INVALID", pa_s, ok_u ? "valid" : "INVALID", pa_u, backing_s);
    return val_str(buf);
}

static const arg_decl_t mem_translate_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "logical guest address"},
};

// `memory.decode_dump(path)` -- write what every physical page decodes to
// (memory_decode_dump), for comparing two builds' decode of one machine.
static DEF_METHOD(method_mem_decode_dump) {
    memory_map_t *mem = (memory_map_t *)object_data(self);
    const char *path = argv[0].s;
    if (!path || !*path)
        return val_err("memory.decode_dump: a file path is required");
    FILE *f = fopen(path, "w");
    if (!f)
        return val_err("memory.decode_dump: cannot write '%s'", path);
    memory_decode_dump(mem, f);
    fclose(f);
    return val_bool(true);
}

static const arg_decl_t mem_decode_dump_args[] = {
    {.name = "path", .kind = VK_STRING, .doc = "file the dump is written to"},
};

static DEF_GETTER(attr_mem_slowpath_count) {
    return val_uint(8, g_mem_slowpath_count);
}

static DEF_GETTER(attr_mem_slowpath_hist) {
    char buf[1024];
    size_t off = 0;
    for (int i = 0; i < 32; i++)
        off += (size_t)snprintf(buf + off, sizeof(buf) - off, "%s$%02X:%llu", i ? " " : "", i,
                                (unsigned long long)g_mem_slowpath_hist[i]);
    return val_str(buf);
}

static const member_t memory_members[] = {
    {.kind = MK_ATTR,
     .name = "ram_size",
     .doc = "Installed RAM in bytes, as the machine's memory map reports it",
     .attr = {.type = VK_UINT, .get = attr_mem_ram_size, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "slowpath_count",
     .flags = M_CAT_ADVANCED,
     .doc = "CPU memory accesses taken through the slow path since process start (diagnostic)",
     .attr = {.type = VK_UINT, .get = attr_mem_slowpath_count, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "slowpath_hist",
     .flags = M_CAT_ADVANCED,
     .doc = "Slow-path accesses bucketed by MB of (masked) address (diagnostic)",
     .attr = {.type = VK_STRING, .get = attr_mem_slowpath_hist, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "rom_size",
     .doc = "Size in bytes of the loaded ROM image",
     .attr = {.type = VK_UINT, .get = attr_mem_rom_size, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "read_cstring",
     .examples = EXAMPLES("machine.memory.read_cstring 0x910"),
     .doc = "Read a quoted, escape-encoded C string at addr",
     .method = {.result_doc = "the string, quoted, with non-printable bytes escaped as \\xNN",
                .args = mem_read_cstring_args,
                .nargs = 2,
                .result = VK_STRING,
                .fn = method_mem_read_cstring}},
    {.kind = MK_METHOD,
     .name = "dump",
     .examples = EXAMPLES("machine.memory.dump 0x400", "machine.memory.dump $pc 32",
     "machine.memory.dump 0x20000 32 context=1", "machine.memory.dump 0x1c0a00 32 physical"),
     .doc = "Hex-dump count bytes at addr",
     .method = {.args = mem_dump_args, .nargs = 4, .result = VK_NONE, .fn = method_mem_dump}},
    {.kind = MK_METHOD,
     .name = "translate",
     .examples = EXAMPLES("machine.memory.translate 0x400"),
     .doc = "Show the debug-path MMU translation of a logical address",
     .method = {.result_doc = "one line: MMU state, the supervisor and user walks, and the physical page's backing",
                .args = mem_translate_args,
                .nargs = 1,
                .result = VK_STRING,
                .fn = method_mem_translate}},
    {.kind = MK_METHOD,
     .name = "decode_dump",
     .flags = M_CAT_ADVANCED,
     .examples = EXAMPLES("machine.memory.decode_dump /tmp/decode.txt"),
     .doc = "Write what every physical page decodes to, as text two builds can compare",
     .method = {.result_doc = "true once the file is written",
                .args = mem_decode_dump_args,
                .nargs = 1,
                .result = VK_BOOL,
                .fn = method_mem_decode_dump}},
};

// The memory map's lifecycle: RAM, saved and loaded over the map as built.
static void memory_life_save(void *self, checkpoint_t *cp) {
    memory_map_checkpoint((memory_map_t *)self, cp);
}
static void memory_life_load(void *self, checkpoint_t *cp) {
    memory_map_load((memory_map_t *)self, cp);
}
// DRAM loses its contents at power-off: a power-on reads zeros.  The map is
// built with its RAM uncleared, so this is the one clear a new machine's RAM
// gets (a restore's is its load).
static void memory_life_power_on(void *self) {
    memory_map_power_on((memory_map_t *)self);
}

// A block a memory map of `params` can load: its RAM record is the RAM the
// description builds, byte for byte.
static bool memory_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)path, (void)facts;
    const memory_params_t *p = params;
    uint64_t size = 0;
    if (!checkpoint_peek_record_size(cp, &size) || size != p->ram_size) {
        LOG(0, "Error: the checkpoint's RAM is %llu bytes; the machine it describes has %u", (unsigned long long)size,
            (unsigned)p->ram_size);
        return false;
    }
    return true;
}

static const object_life_t memory_life = {
    .save = memory_life_save, .load = memory_life_load, .power_on = memory_life_power_on, .check = memory_life_check};

// Built by the engine (machine_build.h): the machine's address space, its RAM
// and ROM, the infrastructure every later construct reaches through cfg.
static void *memory_build_construct(struct object *self, const void *params, struct config *cfg) {
    const memory_params_t *p = params;
    memory_map_t *m = memory_map_init(self, p->address_bits, p->ram_size, p->rom_size, p->bus_err, p->rom);
    cfg->memory_map = m;
    return m;
}

static void memory_build_destroy(void *state, struct config *cfg) {
    if (cfg->memory_map == state)
        cfg->memory_map = NULL;
    memory_map_delete(state);
}

// The memory map's entry (the ROM's bytes are the description's root `rom`)
static const param_field_t memory_fields[] = {
    PARAM_FIELD(memory_params_t, address_bits, PARAM_INT, "address_bits"),
    PARAM_FIELD(memory_params_t, ram_size, PARAM_UINT, "ram_size"),
    PARAM_FIELD(memory_params_t, rom_size, PARAM_UINT, "rom_size"),
    PARAM_FIELD(memory_params_t, bus_err.lo, PARAM_UINT, "bus_err_lo"),
    PARAM_FIELD(memory_params_t, bus_err.hi, PARAM_UINT, "bus_err_hi"),
};
static const object_build_ops_t memory_build = {.fields = memory_fields,
                                                .n_fields = sizeof memory_fields / sizeof memory_fields[0],
                                                .construct = memory_build_construct,
                                                .destroy = memory_build_destroy};

const class_desc_t memory_class = {
    .build = &memory_build,
    .params_size = sizeof(memory_params_t),
    .life = &memory_life,
    .name = "memory",
    .members = memory_members,
    .n_members = sizeof(memory_members) / sizeof(memory_members[0]),
    .doc = "Guest memory: map, peek and poke",
};

// === memory.peek child class ================================================
//
// Three methods (b/w/l) that read sized values from guest memory at a
// caller-supplied address. Used by ${...} interpolation in logpoint
// messages and any expression that needs a peek.
//
// `space` omitted keeps the historical meaning: through the 68K MMU (or the
// Lisa's) on a 68K machine, PHYSICAL on a PowerPC machine.  Given, it means
// the same on every architecture: "logical" is what the running code sees
// at that address (on a PowerPC machine, the data-side translation at the
// live MSR[DR]/MSR[PR], as machine.cpu.mmu.peek reads), "physical" the
// physical page table.  The gs.mem / gs.pstr / gs.cstr template helpers
// read "logical" (#506).

// One sized debug read of the address as the default view reads it.
static uint32_t peek_read_sized(uint32_t addr, unsigned size) {
    return size == 1   ? memory_debug_read_uint8(addr)
           : size == 2 ? memory_debug_read_uint16(addr)
                       : memory_debug_read_uint32(addr);
}

// Whether a logical debug read must translate first: the machine's MMU
// leaves memory_debug_read_* physical (the PowerPC's).
static bool debug_reads_physical(void) {
    const mem_translate_if_t *xif = memory_translate_if();
    return xif && (xif->flags & MEM_XLATE_DEBUG_READS_PHYSICAL);
}

static value_t mem_peek_sized(const char *name, int argc, const value_t *argv, unsigned size) {
    uint32_t addr = (uint32_t)argv[0].u;
    bool have_space = argc >= 2 && argv[1].kind != VK_NONE;
    bool physical;
    if (!debug_parse_space(argc, argv, 1, &physical))
        return val_err("memory.peek.%s: space must be \"logical\" or \"physical\"", name);
    uint32_t v;
    bool translate_first = debug_reads_physical();
    if (!have_space) {
        v = peek_read_sized(addr, size);
    } else if (physical) {
        bool ok;
        v = memory_debug_read_phys(addr, size, &ok);
        if (!ok)
            v = size == 4 ? 0xFFFFFFFFu : (1u << (8 * size)) - 1u; // nothing there: all ones
    } else if (translate_first) {
        // PowerPC logical: within one 4 KB page one translation covers every
        // byte and the read is made at full width (a device register answers
        // at its own width); a read that straddles a page goes byte by byte.
        bool supervisor = debug_cpu_is_supervisor();
        uint32_t pa;
        if ((addr & 0xFFFu) <= 0x1000u - size) {
            bool ok = memory_translate(addr, supervisor, false, &pa, NULL);
            if (!ok)
                return val_err("memory.peek.%s: no translation for $%08X", name, addr);
            v = peek_read_sized(pa, size);
        } else {
            v = 0;
            for (unsigned i = 0; i < size; i++) {
                bool ok = memory_translate(addr + i, supervisor, false, &pa, NULL);
                if (!ok)
                    return val_err("memory.peek.%s: no translation for $%08X", name, addr + i);
                v = (v << 8) | memory_debug_read_uint8(pa);
            }
        }
    } else {
        v = peek_read_sized(addr, size); // 68K / Lisa: the default read is logical
    }
    value_t r = val_uint((uint8_t)size, v);
    r.flags |= VFLAG_HEX;
    return r;
}

static DEF_METHOD(method_mem_peek_b) {
    return mem_peek_sized("b", argc, argv, 1);
}
static DEF_METHOD(method_mem_peek_w) {
    return mem_peek_sized("w", argc, argv, 2);
}
static DEF_METHOD(method_mem_peek_l) {
    return mem_peek_sized("l", argc, argv, 4);
}

// `memory.peek.bytes(addr, count)` — bulk byte read. Returns a
// VK_BYTES blob of at most PEEK_BYTES_MAX bytes (more is refused, not
// trimmed) so the bridge output slot can hold the JSON-encoded payload. Replaces the per-byte fan-out the debug UI's
// memory pane used to do (128 separate gsEval calls → 128 bridge
// round-trips → noticeable lag while stepping). One call now suffices.
// One byte for peek.bytes with an explicit space.  "physical" reads the
// physical page table; "logical" reads through the CPU's own translation on
// every architecture -- the 68K MMU (or the Lisa's) inside
// memory_debug_read_uint8, and on a PowerPC machine, where the plain debug
// read is physical, the core's data-side translation first.
static uint8_t peek_byte_in_space(uint32_t addr, bool physical) {
    if (physical) {
        bool ok;
        uint32_t v = memory_debug_read_phys(addr, 1, &ok);
        return ok ? (uint8_t)v : 0xFF;
    }
    if (debug_reads_physical()) { // the PowerPC
        uint32_t pa;
        bool ok = memory_translate(addr, debug_cpu_is_supervisor(), false, &pa, NULL);
        return ok ? memory_debug_read_uint8(pa) : 0xFF;
    }
    return memory_debug_read_uint8(addr);
}

#define PEEK_BYTES_MAX 65536u

static DEF_METHOD(method_mem_peek_bytes) {
    uint32_t addr = (uint32_t)argv[0].u;
    uint64_t count = argv[1].u;
    // `space` omitted keeps the historical meaning (through the 68K MMU;
    // physical on PowerPC); given, it means the same on every architecture.
    bool have_space = argc >= 3 && argv[2].kind == VK_ENUM;
    bool physical;
    if (!debug_parse_space(argc, argv, 2, &physical))
        return val_err("memory.peek.bytes: space must be \"logical\" or \"physical\"");
    int prev_view;
    value_t err;
    if (!debug_view_begin(argc, argv, 3, physical, &prev_view, &err))
        return err;
    if (count == 0) {
        debug_view_end(prev_view);
        return val_bytes(NULL, 0);
    }
    // The bridge serialises VK_BYTES as "0x<hex>": 64 KB is 128 KB of text,
    // well under the mailbox result limit (GS_MBX_RESULT_MAX, 256 KB).  More
    // is an error: a silently shorter result reads as data.
    if (count > PEEK_BYTES_MAX) {
        debug_view_end(prev_view);
        return val_err("memory.peek.bytes: count %llu is over the limit of %u bytes per call",
                       (unsigned long long)count, PEEK_BYTES_MAX);
    }
    uint8_t *buf = (uint8_t *)malloc(count);
    if (!buf) {
        debug_view_end(prev_view);
        return val_err("memory.peek.bytes: out of memory");
    }
    for (uint64_t i = 0; i < count; i++)
        buf[i] = have_space ? peek_byte_in_space((uint32_t)(addr + i), physical)
                            : memory_debug_read_uint8((uint32_t)(addr + i));
    debug_view_end(prev_view);
    value_t v = val_bytes(buf, (size_t)count);
    free(buf);
    return v;
}

static const arg_decl_t mem_peek_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "guest memory address"},
    {.name = "space",
     .kind = VK_ENUM,
     .enum_values = debug_space_values,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "\"logical\" (what the running code sees: through the CPU's translation) or \"physical\"",
     .default_doc = "68K logical, PowerPC physical"},
};

static const arg_decl_t mem_peek_bytes_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "guest memory address"},
    {.name = "count", .kind = VK_UINT, .doc = "byte count (max 65536)"},
    {.name = "space",
     .kind = VK_ENUM,
     .enum_values = debug_space_values,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "\"logical\" (through the CPU's translation) or \"physical\" (on the Lisa: main memory)",
     .default_doc = "68K logical, PowerPC physical"},
    {.name = "context",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Lisa only: read through this MMU context's segments (0-3; 0 is the operating system's)",
     .default_doc = "the CPU's current context"},
};

static const member_t mem_peek_members[] = {
    {.kind = MK_METHOD,
     .name = "b",
     .examples = EXAMPLES("machine.memory.peek.b 0x12f"),
     .doc = "Read 1 byte at addr",
     .method = {.args = mem_peek_args, .nargs = 2, .result = VK_UINT, .fn = method_mem_peek_b}},
    {.kind = MK_METHOD,
     .name = "w",
     .examples = EXAMPLES("machine.memory.peek.w 0x28e"),
     .doc = "Read 2 bytes (big-endian word) at addr",
     .method = {.args = mem_peek_args, .nargs = 2, .result = VK_UINT, .fn = method_mem_peek_w}},
    {.kind = MK_METHOD,
     .name = "l",
     .examples = EXAMPLES("machine.memory.peek.l 0x16a"),
     .doc = "Read 4 bytes (big-endian long) at addr",
     .method = {.args = mem_peek_args, .nargs = 2, .result = VK_UINT, .fn = method_mem_peek_l}},
    {.kind = MK_METHOD,
     .name = "bytes",
     .examples = EXAMPLES("machine.memory.peek.bytes 0x400 16", "machine.memory.peek.bytes 0x20000 16 logical 1"),
     .doc = "Read count bytes at addr (bulk; max 65536 bytes per call)",
     .method = {.args = mem_peek_bytes_args, .nargs = 4, .result = VK_BYTES, .fn = method_mem_peek_bytes}},
};

static const class_desc_t mem_peek_class = {
    .name = "peek",
    .doc = "Side-effect-free reads of guest memory by width",
    .members = mem_peek_members,
    .n_members = sizeof(mem_peek_members) / sizeof(mem_peek_members[0]),
};

// === memory.poke child class ================================================
//
// Three methods (b/w/l) that write sized values to guest memory at a
// caller-supplied address. Pairs with memory.peek, replacing the legacy
// `set <addr>.<size> <value>` shell form.

// `space` as for memory.peek: omitted, the historical write (through the
// 68K or Lisa MMU; physical on a PowerPC machine); "physical" the physical
// page table, past any translation, the way a card register is reached
// whatever the MMU maps at its address; "logical" what the running code
// sees at that address.
static value_t mem_poke_sized(const char *name, int argc, const value_t *argv, unsigned size) {
    uint32_t addr = (uint32_t)argv[0].u;
    uint32_t v = (uint32_t)argv[1].u;
    bool have_space = argc >= 3 && argv[2].kind != VK_NONE;
    bool physical;
    if (!debug_parse_space(argc, argv, 2, &physical))
        return val_err("memory.poke.%s: space must be \"logical\" or \"physical\"", name);
    if (have_space && physical) {
        memory_debug_write_phys(addr, size, v);
        return val_none();
    }
    if (have_space && debug_reads_physical()) { // PowerPC logical: translate first
        uint32_t pa;
        if (!memory_translate(addr, debug_cpu_is_supervisor(), false, &pa, NULL))
            return val_err("memory.poke.%s: no translation for $%08X", name, addr);
        memory_debug_write_phys(pa, size, v);
        return val_none();
    }
    if (size == 1)
        memory_debug_write_uint8(addr, (uint8_t)v);
    else if (size == 2)
        memory_debug_write_uint16(addr, (uint16_t)v);
    else
        memory_debug_write_uint32(addr, v);
    return val_none();
}

static DEF_METHOD(method_mem_poke_b) {
    return mem_poke_sized("b", argc, argv, 1);
}
static DEF_METHOD(method_mem_poke_w) {
    return mem_poke_sized("w", argc, argv, 2);
}
static DEF_METHOD(method_mem_poke_l) {
    return mem_poke_sized("l", argc, argv, 4);
}

static const arg_decl_t mem_poke_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "guest memory address"},
    {.name = "value", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "value to write"},
    {.name = "space",
     .kind = VK_ENUM,
     .enum_values = debug_space_values,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "\"logical\" (what the running code sees: through the CPU's translation) or \"physical\"",
     .default_doc = "68K logical, PowerPC physical"},
};

static const member_t mem_poke_members[] = {
    {.kind = MK_METHOD,
     .name = "b",
     .examples = EXAMPLES("machine.memory.poke.b 0x12f 0"),
     .doc = "Write 1 byte at addr",
     .method = {.args = mem_poke_args, .nargs = 3, .result = VK_NONE, .fn = method_mem_poke_b}},
    {.kind = MK_METHOD,
     .name = "w",
     .examples = EXAMPLES("machine.memory.poke.w 0x28e 0x3fff"),
     .doc = "Write 2 bytes (big-endian word) at addr",
     .method = {.args = mem_poke_args, .nargs = 3, .result = VK_NONE, .fn = method_mem_poke_w}},
    {.kind = MK_METHOD,
     .name = "l",
     .examples = EXAMPLES("machine.memory.poke.l 0x16a 0"),
     .doc = "Write 4 bytes (big-endian long) at addr",
     .method = {.args = mem_poke_args, .nargs = 3, .result = VK_NONE, .fn = method_mem_poke_l}},
};

static const class_desc_t mem_poke_class = {
    .name = "poke",
    .doc = "Writes to guest memory by width",
    .members = mem_poke_members,
    .n_members = sizeof(mem_poke_members) / sizeof(mem_poke_members[0]),
};

struct object *memory_object_new(struct object *node, memory_map_t *mem, struct object **peek_out,
                                 struct object **poke_out) {
    *peek_out = *poke_out = NULL;
    struct object *obj = object_claim(node, &memory_class, mem, "memory", machine_object());
    if (!obj)
        return NULL;
    object_set_label(obj, "Memory");
    object_set_order(obj, OBJ_ORDER_MEMORY);
    // peek and poke are the memory's: their data is its map, the one their
    // accessors reach through the memory_debug_* helpers (the machine's
    // active map).
    *peek_out = object_new(&mem_peek_class, mem, "peek");
    if (*peek_out)
        object_attach(obj, *peek_out);
    *poke_out = object_new(&mem_poke_class, mem, "poke");
    if (*poke_out)
        object_attach(obj, *poke_out);
    return obj;
}

void memory_object_delete(struct object *obj, struct object *peek, struct object *poke) {
    // Children first
    object_destroy(&peek);
    object_destroy(&poke);
    object_destroy(&obj);
}
