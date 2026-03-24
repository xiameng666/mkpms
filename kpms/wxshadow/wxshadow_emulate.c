/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * W^X Shadow Memory KPM Module - Load Instruction Emulation
 *
 * When a user-space data read hits a shadow page (--x), instead of switching
 * the PTE to the original page (which races with concurrent execution),
 * decode the faulting load instruction, read the requested data from the
 * original page's kernel VA, write the result into pt_regs, and advance PC.
 *
 * Supported ARM64 load classes:
 *   - LDR/LDRB/LDRH/LDRSB/LDRSH/LDRSW  (unsigned immediate)
 *   - LDR/LDRB/LDRH/LDRSB/LDRSH/LDRSW  (pre/post-index, unscaled)
 *   - LDR/LDRB/LDRH/LDRSB/LDRSH/LDRSW  (register offset)
 *   - LDR/LDRSW                          (PC-relative literal)
 *   - LDP/LDNP/LDPSW                     (pair, all index modes)
 *   - LDAR/LDARB/LDARH                   (load-acquire)
 *
 * Unsupported instructions (SIMD/FP loads, exclusive loads, etc.) cause
 * the emulator to return -1 and the caller falls back to page switching.
 *
 * Copyright (C) 2024
 */

#include "wxshadow_internal.h"

/* ========== Instruction field extraction ========== */

#define INSN_RT(insn)    ((insn) & 0x1F)
#define INSN_RN(insn)    (((insn) >> 5) & 0x1F)
#define INSN_RT2(insn)   (((insn) >> 10) & 0x1F)
#define INSN_RM(insn)    (((insn) >> 16) & 0x1F)
#define INSN_SIZE(insn)  (((insn) >> 30) & 0x3)
#define INSN_OPC(insn)   (((insn) >> 22) & 0x3)

/* ========== Helpers ========== */

static inline s64 sext64(u64 val, int bits)
{
    int shift = 64 - bits;
    return (s64)(val << shift) >> shift;
}

static inline u64 reg_val(struct pt_regs *regs, int reg)
{
    if (reg == 31)
        return regs->sp;
    return regs->regs[reg];
}

/*
 * Write to a load destination register.
 * Rt == 31 means XZR in load context → value is discarded.
 */
static inline void set_load_dst(struct pt_regs *regs, int rt, u64 val)
{
    if (rt < 31)
        regs->regs[rt] = val;
}

/* Write base register (Rn == 31 → SP) for writeback */
static inline void set_base_reg(struct pt_regs *regs, int rn, u64 val)
{
    if (rn == 31)
        regs->sp = val;
    else if (rn < 31)
        regs->regs[rn] = val;
}

/*
 * Read a 32-bit instruction from user virtual address via PTE walk.
 * Works even if the page is execute-only (--x).
 */
static int read_user_insn(void *mm, unsigned long uva, u32 *out)
{
    u64 *ptep;
    u64 pte_val;
    unsigned long pfn, offset;
    void *kaddr;

    ptep = get_user_pte(mm, uva & PAGE_MASK, NULL);
    if (!ptep)
        return -1;

    pte_val = *(volatile u64 *)ptep;
    if (!(pte_val & PTE_VALID))
        return -1;

    pfn = (pte_val & 0x0000FFFFFFFFF000UL) >> PAGE_SHIFT;
    kaddr = pfn_to_kaddr(pfn);
    if (!is_kva((unsigned long)kaddr))
        return -1;

    offset = uva & ~PAGE_MASK;
    if (offset + 4 > PAGE_SIZE)
        return -1;

    *out = *(volatile u32 *)((char *)kaddr + offset);
    return 0;
}

/*
 * Read from the original (unpatched) page content.
 * Returns 0 on success, -1 if the access exceeds page boundary.
 */
static int read_original(struct wxshadow_page *page, unsigned long addr,
                         void *buf, int size)
{
    unsigned long offset = addr - page->page_addr;
    void *kaddr;

    if (offset + (unsigned long)size > PAGE_SIZE)
        return -1;

    kaddr = pfn_to_kaddr(page->pfn_original);
    if (!is_kva((unsigned long)kaddr))
        return -1;

    memcpy(buf, (char *)kaddr + offset, size);
    return 0;
}

/*
 * Apply zero/sign extension to a loaded value.
 *
 * @raw:  raw bytes loaded (little-endian, zero-padded to u64)
 * @size: access size in bytes (1, 2, 4, 8)
 * @sign: 0 = zero-extend, 1 = sign-extend to Xt, 2 = sign-extend to Wt
 */
static u64 extend_value(u64 raw, int size, int sign)
{
    int bits = size * 8;

    if (sign == 1)
        return (u64)sext64(raw, bits);
    if (sign == 2)
        return (u64)(u32)(s32)sext64(raw, bits);
    return raw;
}

/*
 * Decode access parameters from size[31:30] and opc[23:22] fields.
 * Returns access size in bytes, or -1 for stores / undefined.
 * Sets *sign_mode: 0=zero, 1=sign-to-64, 2=sign-to-32.
 */
static int decode_ldr_params(int size, int opc, int *sign_mode)
{
    *sign_mode = 0;
    switch (opc) {
    case 0:
        return -1;                       /* STR */
    case 1:
        return 1 << size;               /* LDR (zero-ext) */
    case 2:
        if (size == 3) return -1;        /* PRFM or undef */
        *sign_mode = 1;
        return (size == 2) ? 4 : (1 << size); /* LDRSW / LDRSB Xt / LDRSH Xt */
    case 3:
        if (size >= 2) return -1;        /* undef */
        *sign_mode = 2;
        return 1 << size;               /* LDRSB Wt / LDRSH Wt */
    }
    return -1;
}

/* ========== Instruction-class emulators ========== */

/*
 * LDR/LDRB/LDRH/LDRSB/LDRSH/LDRSW  (unsigned immediate)
 * size 111 0 01 opc imm12 Rn Rt        (V=0)
 */
static int emul_ldr_uimm(struct wxshadow_page *page,
                          struct pt_regs *regs, u32 insn)
{
    int size, opc, rn, rt, sign, access;
    unsigned long imm12, addr;
    u64 raw = 0;

    if ((insn & 0x3F000000) != 0x39000000)
        return -1;

    size   = INSN_SIZE(insn);
    opc    = INSN_OPC(insn);
    rn     = INSN_RN(insn);
    rt     = INSN_RT(insn);
    imm12  = (insn >> 10) & 0xFFF;

    access = decode_ldr_params(size, opc, &sign);
    if (access < 0) return -1;

    addr = reg_val(regs, rn) + (imm12 << size);
    if ((addr & PAGE_MASK) != page->page_addr) return -1;
    if (read_original(page, addr, &raw, access) < 0) return -1;

    set_load_dst(regs, rt, extend_value(raw, access, sign));
    return 0;
}

/*
 * LDR/LDRB/LDRH/LDRSB/LDRSH/LDRSW  (immediate: pre/post-index, unscaled)
 * size 111 0 00 opc 0 imm9 idx Rn Rt   (V=0, bit[21]=0)
 * idx: 00=unscaled(LDUR)  01=post  10=unprivileged(LDTR)  11=pre
 */
static int emul_ldr_idx(struct wxshadow_page *page,
                         struct pt_regs *regs, u32 insn)
{
    int size, opc, rn, rt, idx, sign, access;
    s64 imm9;
    unsigned long base, addr;
    u64 raw = 0;

    /* bits[29:27]=111, V=0, [25:24]=00, bit[21]=0; opc excluded from mask */
    if ((insn & 0x3F200000) != 0x38000000)
        return -1;

    size = INSN_SIZE(insn);
    opc  = INSN_OPC(insn);
    rn   = INSN_RN(insn);
    rt   = INSN_RT(insn);
    idx  = (insn >> 10) & 0x3;
    imm9 = sext64((insn >> 12) & 0x1FF, 9);

    if (idx == 2) return -1;              /* LDTR – skip */

    access = decode_ldr_params(size, opc, &sign);
    if (access < 0) return -1;

    base = reg_val(regs, rn);
    addr = (idx == 1) ? base : base + imm9; /* post: addr=base */

    if ((addr & PAGE_MASK) != page->page_addr) return -1;
    if (read_original(page, addr, &raw, access) < 0) return -1;

    set_load_dst(regs, rt, extend_value(raw, access, sign));

    /* Writeback for post-index(01) and pre-index(11) */
    if (idx == 1 || idx == 3)
        set_base_reg(regs, rn, base + imm9);

    return 0;
}

/*
 * LDR/LDRB/LDRH/LDRSB/LDRSH/LDRSW  (register offset)
 * size 111 0 00 opc 1 Rm option S 10 Rn Rt   (V=0)
 */
static int emul_ldr_reg(struct wxshadow_page *page,
                         struct pt_regs *regs, u32 insn)
{
    int size, opc, rn, rt, rm, option, S, sign, access;
    unsigned long base, off, addr;
    u64 raw = 0;

    /* bits[29:27]=111, V=0, [25:24]=00, bit[21]=1, bits[11:10]=10; opc excluded */
    if ((insn & 0x3F200C00) != 0x38200800)
        return -1;

    size   = INSN_SIZE(insn);
    opc    = INSN_OPC(insn);
    rn     = INSN_RN(insn);
    rt     = INSN_RT(insn);
    rm     = INSN_RM(insn);
    option = (insn >> 13) & 0x7;
    S      = (insn >> 12) & 0x1;

    access = decode_ldr_params(size, opc, &sign);
    if (access < 0) return -1;

    base = reg_val(regs, rn);
    off  = reg_val(regs, rm);

    switch (option) {
    case 2: off = (u32)off;                   break; /* UXTW */
    case 3:                                    break; /* LSL / UXTX */
    case 6: off = (u64)(s64)(s32)(u32)off;    break; /* SXTW */
    case 7:                                    break; /* SXTX */
    default: return -1;
    }
    if (S) off <<= size;

    addr = base + off;
    if ((addr & PAGE_MASK) != page->page_addr) return -1;
    if (read_original(page, addr, &raw, access) < 0) return -1;

    set_load_dst(regs, rt, extend_value(raw, access, sign));
    return 0;
}

/*
 * LDR / LDRSW  (PC-relative literal)
 * opc 011 0 00 imm19 Rt   (V=0)
 */
static int emul_ldr_literal(struct wxshadow_page *page,
                             struct pt_regs *regs, u32 insn)
{
    int opc, rt, sign, access;
    s64 imm19;
    unsigned long addr;
    u64 raw = 0;

    if ((insn & 0x3F000000) != 0x18000000)
        return -1;

    opc = (insn >> 30) & 0x3;
    rt  = INSN_RT(insn);
    imm19 = sext64((insn >> 5) & 0x7FFFF, 19);

    switch (opc) {
    case 0: access = 4; sign = 0; break;   /* LDR Wt */
    case 1: access = 8; sign = 0; break;   /* LDR Xt */
    case 2: access = 4; sign = 1; break;   /* LDRSW Xt */
    default: return -1;                     /* PRFM */
    }

    addr = regs->pc + (imm19 << 2);
    if ((addr & PAGE_MASK) != page->page_addr) return -1;
    if (read_original(page, addr, &raw, access) < 0) return -1;

    set_load_dst(regs, rt, extend_value(raw, access, sign));
    return 0;
}

/*
 * LDP / LDNP / LDPSW  (pair: signed-offset, pre-index, post-index, no-allocate)
 * opc 101 0 idx L imm7 Rt2 Rn Rt1   (V=0, L=1)
 * idx: 000=LDNP  001=post  010=signed  011=pre
 */
static int emul_ldp(struct wxshadow_page *page,
                     struct pt_regs *regs, u32 insn)
{
    int opc, idx, rt1, rt2, rn, sign, elem_size, shift;
    s64 imm7;
    unsigned long base, addr1, addr2;
    u64 raw1 = 0, raw2 = 0;

    /* bits [29:26]=1010 (V=0), bit[22]=L=1 */
    if ((insn & 0x3C400000) != 0x28400000)
        return -1;

    opc = (insn >> 30) & 0x3;
    idx = (insn >> 23) & 0x7;
    rt1 = INSN_RT(insn);
    rt2 = INSN_RT2(insn);
    rn  = INSN_RN(insn);
    imm7 = sext64((insn >> 15) & 0x7F, 7);

    if (idx > 3) return -1;               /* reserved */
    if (opc == 3) return -1;              /* reserved */

    switch (opc) {
    case 0: elem_size = 4; sign = 0; break; /* LDP 32-bit */
    case 1: elem_size = 4; sign = 1; break; /* LDPSW */
    case 2: elem_size = 8; sign = 0; break; /* LDP 64-bit */
    default: return -1;
    }

    shift = 2 + (opc >> 1);               /* 2 for 4-byte, 3 for 8-byte */
    base = reg_val(regs, rn);

    if (idx == 1)
        addr1 = base;                     /* post-index */
    else
        addr1 = base + (imm7 << shift);   /* signed / pre / no-alloc */

    addr2 = addr1 + elem_size;

    /* Both loads must be within the same shadow page */
    if ((addr1 & PAGE_MASK) != page->page_addr) return -1;
    if ((addr2 + elem_size - 1) > (page->page_addr + PAGE_SIZE - 1)) return -1;

    if (read_original(page, addr1, &raw1, elem_size) < 0) return -1;
    if (read_original(page, addr2, &raw2, elem_size) < 0) return -1;

    set_load_dst(regs, rt1, extend_value(raw1, elem_size, sign));
    set_load_dst(regs, rt2, extend_value(raw2, elem_size, sign));

    /* Writeback: post(1) and pre(3) */
    if (idx == 1 || idx == 3)
        set_base_reg(regs, rn, base + (imm7 << shift));

    return 0;
}

/*
 * LDAR / LDARB / LDARH  (load-acquire)
 * size 00 1000 1 1 0 11111 1 11111 Rn Rt
 */
static int emul_ldar(struct wxshadow_page *page,
                      struct pt_regs *regs, u32 insn)
{
    int size, rn, rt, access;
    unsigned long addr;
    u64 raw = 0;

    /* Fixed bits [29:10] for LDAR: 00100011011111111111 */
    if ((insn & 0x3FFFFC00) != 0x08DFFC00)
        return -1;

    size   = INSN_SIZE(insn);
    rn     = INSN_RN(insn);
    rt     = INSN_RT(insn);
    access = 1 << size;

    addr = reg_val(regs, rn);
    if ((addr & PAGE_MASK) != page->page_addr) return -1;
    if (read_original(page, addr, &raw, access) < 0) return -1;

    set_load_dst(regs, rt, raw);
    return 0;
}

/* ========== Main entry point ========== */

/**
 * wxshadow_emulate_read - Emulate a load that faulted on a shadow page.
 *
 * @page:       shadow page info (must be in WX_STATE_SHADOW_X)
 * @regs:       pt_regs of the faulting user context
 * @fault_addr: FAR (fault address register value)
 * @mm:         faulting process's mm_struct
 * @esr:        ESR value for the data abort
 *
 * On success, the destination register(s) in @regs are updated with data
 * from the original page, PC is advanced by 4, and 0 is returned.
 * On failure (unrecognised instruction, cross-page access, etc.) -1 is
 * returned and the caller should fall back to page-table switching.
 */
int wxshadow_emulate_read(struct wxshadow_page *page,
                           struct pt_regs *regs,
                           unsigned long fault_addr,
                           void *mm,
                           unsigned int esr)
{
    u32 insn;

    if (!page || !regs || !mm)
        return -1;

    /* Cache-maintenance fault (DC CVAU etc.): just skip the instruction */
    if (esr & ESR_ELx_CM) {
        regs->pc += AARCH64_INSN_SIZE;
        return 0;
    }

    /* Read the faulting instruction via page-table walk */
    if (read_user_insn(mm, regs->pc, &insn) < 0)
        return -1;

    /*
     * Try each instruction class in rough order of probability.
     * Each emulator returns 0 if it matched and emulated the instruction,
     * or -1 if the encoding does not match.
     */
    if (emul_ldr_uimm(page, regs, insn) == 0)    goto done;
    if (emul_ldr_idx(page, regs, insn) == 0)      goto done;
    if (emul_ldp(page, regs, insn) == 0)           goto done;
    if (emul_ldr_reg(page, regs, insn) == 0)       goto done;
    if (emul_ldr_literal(page, regs, insn) == 0)   goto done;
    if (emul_ldar(page, regs, insn) == 0)           goto done;

    /* Instruction not recognised – caller will fall back */
    return -1;

done:
    regs->pc += AARCH64_INSN_SIZE;
    return 0;
}
