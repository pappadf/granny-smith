// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu_pmmu.h
// The system-control code the 68020 and 68030 cores share: MOVEC over the
// 020/030 control-register set, and the PMMU instruction steps the 68030's
// on-chip PMMU and the 68020's MC68851 coprocessor execute alike -- the
// function-code operand, PMOVE of TC and of a 64-bit root pointer, PLOAD and
// PTEST.  Each core keeps only its own dispatch over them (cpu_pmmu_general in
// cpu_68030.c, cpu_pmmu851_general in cpu_68020.c).
//
// A template, not a header: included once by cpu_68030.c and once by
// cpu_68020.c, after cpu_ops.h, with the including core's CPU_DECODER_IS_*
// set.  The MC68851's differences compile under CPU_DECODER_IS_68020 only, so
// the 68030 core builds to the code it had.  The includer defines
// CPU_CACR_WRITABLE, the CACR bits its MOVEC stores.

#ifndef CPU_PMMU_H
#define CPU_PMMU_H

#if !defined(CPU_DECODER_IS_68030) || defined(CPU_DECODER_IS_68040)
#error "cpu_pmmu.h belongs to the 68020 and 68030 core TUs"
#endif
#ifndef CPU_CACR_WRITABLE
#error "the including core defines CPU_CACR_WRITABLE"
#endif

#include "cpu_movec.h"
#include "mmu.h"
#include "pmmu_ext.h"

// The function code a PLOAD, PTEST or PFLUSH names in extension bits 4:0
// (MC68030UM 7.4.27, 7.4.30; M68000PRM PFLUSH/PLOAD/PTEST (MC68851)): 1xxxx an
// immediate FC (bits 2:0 on the 68030, 3:0 on the 851), 01xxx the low bits of
// Dn, 00000 SFC, 00001 DFC.  Only bit 2 (supervisor) reaches the walker.
static uint32_t pmmu_fc(cpu_t *cpu, uint32_t fc_spec) {
    if (fc_spec & 0x10u)
        return fc_spec & 7u; // immediate FC
    if (fc_spec & 0x08u)
        return cpu->d[fc_spec & 7u] & 7u; // Dn low 3 bits
    if (fc_spec == 0)
        return cpu->sfc;
    if (fc_spec == 1)
        return cpu->dfc;
    return cpu->supervisor != 0 ? 5u : 1u; // undefined encoding -- fall back
}

// Raise one of the PMMU's post-instruction exceptions (configuration error,
// and on the 851 its illegal-operation and access-level ones): the stacked PC
// is the next instruction.  The 68030 takes them as its own exceptions,
// Format $0; the MC68851 returns the take-post-instruction-exception primitive,
// and the 68020 stacks the six-word Format $2 frame for it (MC68020UM 7.4.20,
// MC68851UM 6.3.2).
static void pmmu_post_exception(cpu_t *cpu, uint32_t vector) {
#ifdef CPU_DECODER_IS_68020
    exception_format(cpu, vector, cpu->pc, cpu_get_sr(cpu), 2);
#else
    exception(cpu, vector, cpu->pc, cpu_get_sr(cpu));
#endif
}

// A 32-bit PMMU register operand, read from or written to <ea>.  The 68030's
// PMOVE takes memory operands only, so it goes straight to the address (its
// decode leaves a register-direct operand at the top of memory, see
// calculate_ea); the MC68851 also moves its 32-bit and narrower registers to
// and from Dn and An (M68000PRM PMOVE (MC68851), "Instruction Format 1").
#ifdef CPU_DECODER_IS_68020
#define PMMU_READ32(mode_, reg_)        read_ea_32(cpu, (uint16_t)(((mode_) << 3) | (reg_)), true)
#define PMMU_WRITE32(mode_, reg_, val_) write_ea_32(cpu, (uint16_t)(mode_), (uint16_t)(reg_), (val_))
#else
#define PMMU_READ32(mode_, reg_) memory_read_uint32(calculate_ea(cpu, 4, (mode_), (reg_), true))
#define PMMU_WRITE32(mode_, reg_, val_)                                                                                \
    do {                                                                                                               \
        uint32_t pw_ea_ = calculate_ea(cpu, 4, (mode_), (reg_), true);                                                 \
        if (!g_bus_error_pending) /* the address word's fetch may have faulted */                                      \
            memory_write_uint32(pw_ea_, (val_));                                                                       \
    } while (0)
#endif

// PMOVE of a 64-bit root pointer (SRP or CRP, and the 851's DRP): to <ea>
// (rw = 1) or from it.  root is NULL with no MMU; fd (Force Descriptor, 68030
// only) suppresses the ATC flush.
static void pmove_root(cpu_t *cpu, mmu_state_t *mmu, uint32_t ea_mode, uint32_t ea_reg, uint32_t rw, uint32_t fd,
                       uint64_t *root) {
    uint32_t ea = calculate_ea(cpu, 8, ea_mode, ea_reg, true);
    if (rw) {
        if (g_bus_error_pending)
            return; // the address word's fetch faulted: no store
        uint64_t val = root ? *root : 0;
        memory_write_uint32(ea, (uint32_t)(val >> 32));
        memory_write_uint32(ea + 4, (uint32_t)val);
        return;
    }
    // A faulting operand fetch must not commit a half-read root.
    // Every comparable multi-access op guards; cpu_pmmu_general did
    // not, so a bus error on either long left the register loaded
    // from whatever the failed read returned.
    uint32_t upper = memory_read_uint32(ea);
    if (g_bus_error_pending)
        return;
    uint32_t lower = memory_read_uint32(ea + 4);
    if (g_bus_error_pending)
        return;
    if (!root)
        return;
    *root = ((uint64_t)upper << 32) | lower;
    // Validate DT field (bits 1:0 of upper word)
    if ((upper & 3) == DESC_DT_INVALID) {
        // MC68030UM 9.7.5.3: the register is loaded before the
        // exception is taken (commit-then-except -- this is a
        // post-instruction exception, so validate-before-commit
        // would be wrong).  The flush was being skipped by the
        // early break, leaving ATC entries from the old root.
        // (MC68851UM 6.1.1.4: the 851 refuses an invalid root the same way.)
        mmu_invalidate_tlb(mmu);
        pmmu_post_exception(cpu, M68K_VEC_MMU_CONFIG);
        return;
    }
#ifdef CPU_DECODER_IS_68020
    // MC68851UM 5.3, 6.1.1: a CRP load searches the root pointer table and
    // reports the task alias in PCSR; a DRP load touches only DMA entries,
    // which no CPU access ever uses.
    if (root == &mmu->crp) {
        mmu851_crp_loaded(mmu);
        return;
    }
    if (root == &mmu->drp)
        return;
#endif
    if (!fd)
        mmu_invalidate_tlb(mmu);
}

// PMOVE of TC: to <ea> (rw = 1) or from it.  With E set, the consistency
// check (MC68030UM 9.7.5.3; MC68851UM 6.1.3) takes the configuration
// exception; fd (68030 only) suppresses the ATC flush.
static void pmove_tc(cpu_t *cpu, mmu_state_t *mmu, uint32_t ea_mode, uint32_t ea_reg, uint32_t rw, uint32_t fd) {
    if (rw) {
        // TC → EA
        PMMU_WRITE32(ea_mode, ea_reg, mmu ? mmu->tc : 0);
        return;
    }
    // EA → TC
    uint32_t val = PMMU_READ32(ea_mode, ea_reg);
    if (g_bus_error_pending)
        return;
    if (!mmu)
        return;
    // FD (Force Descriptor) bit 8: when set, suppress ATC flush.
    // Used by ROM "swap MMU state" sequences that need the OLD
    // mapping to remain valid for the immediately following
    // operand fetch (e.g. IIfx $40804C02 PMOVEFD CRP / $40804C06
    // PMOVE TC — the TC operand at $8(A0) lives in the OLD
    // mapping and a premature ATC flush in PMOVEFD CRP makes it
    // unreachable, faulting the TC load and causing the boot's
    // reset loop).
    // CACR bit 0 (EI on the 030, E on the 020): the instruction cache keeps
    // serving the code around the PC across the switch (mmu.h).
    if ((cpu->cacr & 1u) && !mmu->enabled && TC_ENABLE(val))
        mmu_icache_hold(mmu, cpu->pc, cpu->supervisor);
    mmu->tc = val;
    mmu->enabled = TC_ENABLE(val) != 0;
    // Validate TC configuration: IS + PS + the TIx fields up to the first zero
    // one must equal 32 (MC68030UM 9.7.2: "The TIx fields are added together
    // until a zero field is reached"; the fields after it are ignored).
    // PS field (bits 23:20) holds the page size exponent directly (valid: 8–15)
    if (mmu->enabled) {
        uint32_t sum = TC_IS(val) + TC_PS(val);
        const uint32_t tix[4] = {TC_TIA(val), TC_TIB(val), TC_TIC(val), TC_TID(val)};
        for (int i = 0; i < 4 && tix[i]; i++)
            sum += tix[i];
        // MC68030UM 9.7.5.3: the consistency check fails if the
        // sum is not 32, AND separately if PS holds one of the
        // reserved values $0-$7.  Only the sum was checked.
        // (MC68851UM 6.1.3.4: "Page size bit [3] must always be one.")
        if (sum != 32 || TC_PS(val) < 8) {
            // MC68030UM 9.7.2: "If an MMU configuration
            // exception occurs, the TC register is updated with
            // the data, and the E bit is cleared."  Leaving
            // enabled set returned a guest probing for a
            // supported configuration from vector 56 with
            // translation still ON.  The flush must happen too,
            // or ATC entries built under the old TC would be
            // stranded.
            mmu->enabled = false;
            mmu_invalidate_tlb(mmu);
            pmmu_post_exception(cpu, M68K_VEC_MMU_CONFIG);
            return;
        }
    }
    if (!fd)
        mmu_invalidate_tlb(mmu);
}

// PLOAD: walk the tables for the <ea> named under the FC operand and load the
// translation.  rw = 0 is PLOADW (a write: sets M), 1 PLOADR.  The 68030 runs
// it whatever TC.E says (M68000PRM PLOAD); the MC68851 takes its illegal-
// operation exception when TC.E is clear.
static void pmmu_pload(cpu_t *cpu, mmu_state_t *mmu, const pmmu_ext_t *x, uint32_t ea_mode, uint32_t ea_reg) {
    if (!mmu)
        return;
    // FC specifier in extension word bits 4:0 (per MC68030UM § 7.4.27),
    // same encoding as PTEST: 1xxxx → immediate FC = bits 2:0,
    // 01xxx → FC from data register Dn, 00000 → SFC, 00001 → DFC.
    // Walking the wrong root (always cpu->supervisor) would load the
    // ATC with a translation from the supervisor-side root for a
    // user-FC PLOAD.
    uint32_t fc = pmmu_fc(cpu, x->fc5);
    bool fc_supervisor = (fc & 4u) != 0;
    uint32_t ea = calculate_ea(cpu, 4, ea_mode, ea_reg, true);
#ifdef CPU_DECODER_IS_68020
    if (!mmu->enabled) {
        pmmu_post_exception(cpu, M68K_VEC_MMU_ILLOP);
        return;
    }
#endif
    mmu_pload(mmu, ea, x->rw == 0, fc_supervisor);
}

// PTEST: test the translation of the <ea> named under the FC operand into
// the MMUSR (the 851's PSR), optionally returning the last descriptor's
// address in An.  Returns false after an F-line trap for a level-0 PTEST that
// names An.  The MC68851 takes its illegal-operation exception when TC.E is
// clear.
static bool pmmu_ptest(cpu_t *cpu, mmu_state_t *mmu, const pmmu_ext_t *x, uint16_t opcode, uint32_t ea_mode,
                       uint32_t ea_reg) {
    // Extension word bit 9 is the PTEST RW flag: per MC68030UM, 0 = PTESTW
    // (simulate a write access), 1 = PTESTR (simulate a read access).  Our
    // mmu_test_address takes `write` meaning "test as write", so map the
    // bit directly (rw==0 → write=true).
    bool write = (x->rw == 0);
    uint32_t a_field = x->fd; // 1 = write descriptor addr to An
    uint32_t a_reg = x->mask;
    uint32_t level = x->sel;
    // M68000PRM PTEST, "Level field": "When this field contains 0, the A
    // field and the register field must also be 0.  The instruction takes
    // an F-line exception when the level field is 0 and the A field is not
    // 0."  A level-0 PTEST searches only the ATC, so there is no "last
    // descriptor searched" to hand back, which is why the encoding is
    // illegal rather than merely useless.
    if (level == 0 && a_field != 0) {
        f_trap(cpu, opcode);
        return false;
    }
    // FC specifier in extension word bits 4:0 (per MC68030UM § 7.4.30):
    //   1xxxx → immediate FC = bits 2:0
    //   01xxx → FC from data register Dn where n = bits 2:0
    //   00000 → FC from SFC register
    //   00001 → FC from DFC register
    // The aux kernel's soft-walk helper issues `PTESTW D0,(A0),#7,A0`
    // with D0 = user-data FC (1), and relies on PTEST walking the CRP
    // (user root) not the SRP (supervisor root).  Walking the wrong
    // root returns the supervisor 32-MB identity descriptor and makes
    // the shlib loader write libc1_s bytes to supervisor-mapped
    // phys (which is not where user pages actually live).
    uint32_t fc = pmmu_fc(cpu, x->fc5);
    bool fc_supervisor = (fc & 4u) != 0; // FC bit 2 = supervisor
    uint32_t ea = calculate_ea(cpu, 4, ea_mode, ea_reg, true);
    if (mmu) {
#ifdef CPU_DECODER_IS_68020
        if (!mmu->enabled) {
            pmmu_post_exception(cpu, M68K_VEC_MMU_ILLOP);
            return true;
        }
#endif
        uint32_t desc_addr = 0;
        uint16_t status = mmu_ptest(mmu, ea, write, fc_supervisor, level, &desc_addr);
        mmu->mmusr = status;
        // A-reg output: per MC68030UM, when the A-reg field is specified,
        // the CPU writes the physical address of the last descriptor
        // examined during the walk into the selected A-register.  The aux
        // kernel's soft-walk helper uses `PTESTW ...,An` to read the PTE
        // it just tested — without this, the helper sees a stale An and
        // then reads nonsense memory, propagating an EFAULT up through
        // uiomove/readi into the shlib loader as errno=ENOEXEC.
        if (a_field)
            cpu->a[a_reg] = desc_addr;
    }
    return true;
}

// MOVEC over the 020/030 control-register set (MC68020UM 2.3, MC68030UM
// 1.3.2): SFC, DFC, USP, VBR, MSP, ISP (cpu_movec.h), CACR and CAAR.  Called
// from OP_MOVEC_RC_RN / OP_MOVEC_RN_RC after the privilege check in SUPER().
// Returns 1 on success; calls illegal_instruction() and returns 0 on unknown
// control register.
static int cpu_movec_rc_rn(cpu_t *cpu) {
    movec_ext_t x = movec_ext(cpu);
    uint32_t val = 0;
    if (!movec_common_read(cpu, x.rc, &val)) {
        switch (x.rc) {
        case 0x002:
            val = cpu->cacr;
            break;
        case 0x802:
            val = cpu->caar;
            break;
        default:
            illegal_instruction(cpu);
            return 0;
        }
    }
    *x.rn = val;
    return 1;
}

static int cpu_movec_rn_rc(cpu_t *cpu) {
    movec_ext_t x = movec_ext(cpu);
    uint32_t val = *x.rn;
    if (movec_common_write(cpu, x.rc, val))
        return 1;
    switch (x.rc) {
    case 0x002:
        cpu->cacr = val & CPU_CACR_WRITABLE;
        break; /* the clear bits (C/CE) are write-only: they read back zero */
    case 0x802:
        cpu->caar = val;
        break; /* cache address register: no-op */
    default:
        illegal_instruction(cpu);
        return 0;
    }
    return 1;
}

#endif // CPU_PMMU_H
