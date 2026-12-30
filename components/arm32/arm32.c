/*
 * ARMv3 CPU core (ARM610 / ARM710) with CP15 2-level MMU.
 * Supports 26-bit (Prog26/Data26) and 32-bit (Prog32/Data32) modes,
 * MRS/MSR, banked ABT/UND modes, SWP/SWPB, MUL/MLA, and hardware
 * 2-level page table walking with a 256-entry software TLB.
 */
#include <string.h>
#include "arm32.h"

static inline bool mode_is_32(uint32_t cpsr)
{
    return (cpsr & 0x10u) != 0;
}

static inline bool mode_is_user(uint32_t cpsr)
{
    uint32_t m = cpsr & 0x0Fu;
    return m == 0x00u;
}

static inline int bank_index(uint32_t cpsr)
{
    switch (cpsr & 0x0Fu) {
    case 0x01: return 0; /* FIQ */
    case 0x02: return 1; /* IRQ */
    case 0x03: return 2; /* SVC */
    case 0x07: return 3; /* ABT */
    case 0x0B: return 4; /* UND */
    default:   return -1; /* USR */
    }
}

static void switch_mode(arm32_t *c, uint32_t new_cpsr)
{
    int old_b = bank_index(c->cpsr);
    int new_b = bank_index(new_cpsr);
    if (old_b == new_b) {
        c->cpsr = new_cpsr;
        return;
    }

    /* Save outgoing bank */
    if (old_b == 0) {
        memcpy(c->fiq_r, &c->r[8], 7 * sizeof(uint32_t));
        memcpy(&c->r[8], c->usr_r, 5 * sizeof(uint32_t));
        c->spsr_bank[0] = c->spsr;
    } else if (old_b < 0) {
        memcpy(c->usr_r, &c->r[8], 7 * sizeof(uint32_t));
    } else {
        uint32_t *dst = old_b == 1 ? c->irq_r : old_b == 2 ? c->svc_r : old_b == 3 ? c->abt_r : c->und_r;
        dst[0] = c->r[13];
        dst[1] = c->r[14];
        c->spsr_bank[old_b] = c->spsr;
    }

    /* Load incoming bank */
    if (new_b == 0) {
        memcpy(c->usr_r, &c->r[8], 5 * sizeof(uint32_t));
        memcpy(&c->r[8], c->fiq_r, 7 * sizeof(uint32_t));
        c->spsr = c->spsr_bank[0];
    } else if (new_b < 0) {
        c->r[13] = c->usr_r[5];
        c->r[14] = c->usr_r[6];
    } else {
        const uint32_t *src = new_b == 1 ? c->irq_r : new_b == 2 ? c->svc_r : new_b == 3 ? c->abt_r : c->und_r;
        c->r[13] = src[0];
        c->r[14] = src[1];
        c->spsr = c->spsr_bank[new_b];
    }

    c->cpsr = new_cpsr;
}

/* Pack CPSR + PC into legacy 26-bit R15 representation */
static inline uint32_t pack_r15_26(const arm32_t *c, uint32_t pc)
{
    uint32_t psr = (c->cpsr & ARM32_FLAGS) |
                   ((c->cpsr & ARM32_I) ? 0x08000000u : 0u) |
                   ((c->cpsr & ARM32_F) ? 0x04000000u : 0u) |
                   (c->cpsr & 0x03u);
    return psr | (pc & 0x03FFFFFCu);
}

/* Apply legacy 26-bit PSR bits from val into CPSR */
static void set_psr_26(arm32_t *c, uint32_t val, bool priv_bits)
{
    uint32_t nc = (c->cpsr & ~ARM32_FLAGS) | (val & ARM32_FLAGS);
    if (priv_bits && !mode_is_user(c->cpsr)) {
        nc &= ~(ARM32_I | ARM32_F | ARM32_MODE_MASK);
        if (val & 0x08000000u) nc |= ARM32_I;
        if (val & 0x04000000u) nc |= ARM32_F;
        nc |= (val & 0x03u);
    }
    switch_mode(c, nc);
}

static inline uint32_t read_pc_operand(const arm32_t *c, uint32_t pc_plus_8)
{
    return mode_is_32(c->cpsr) ? pc_plus_8 : pack_r15_26(c, pc_plus_8);
}

static inline bool cond_pass(uint32_t cond, uint32_t cpsr)
{
    if (cond == 0xE) return true;
    uint32_t n = (cpsr >> 31) & 1;
    uint32_t z = (cpsr >> 30) & 1;
    uint32_t cv = (cpsr >> 29) & 1;
    uint32_t v = (cpsr >> 28) & 1;
    switch (cond) {
    case 0x0: return z != 0;
    case 0x1: return z == 0;
    case 0x2: return cv != 0;
    case 0x3: return cv == 0;
    case 0x4: return n != 0;
    case 0x5: return n == 0;
    case 0x6: return v != 0;
    case 0x7: return v == 0;
    case 0x8: return cv && !z;
    case 0x9: return !cv || z;
    case 0xA: return n == v;
    case 0xB: return n != v;
    case 0xC: return !z && (n == v);
    case 0xD: return z || (n != v);
    default:  return false;
    }
}

/* ---- CP15 2-level MMU ---- */

void arm32_tlb_flush(arm32_t *c)
{
    c->tlb_gen++;
    if (c->tlb_gen == 0) {
        memset(c->tlb, 0, sizeof(c->tlb));
        c->tlb_gen = 1;
    }
}

static bool ap_check(uint32_t ap, bool user, bool write, uint32_t ctrl)
{
    switch (ap & 3u) {
    case 0:
        if (write) return false;
        if (ctrl & ARM32_CP15_R) return true;
        if (ctrl & ARM32_CP15_S) return !user;
        return false;
    case 1:
        return !user;
    case 2:
        return !user || !write;
    default: /* 3 */
        return true;
    }
}

static bool mmu_walk(arm32_t *c, uint32_t va, bool write, bool user,
                     bool record_fault, uint32_t *pa_out, uint8_t *perm_out)
{
    if (!(c->cp15_ctrl & ARM32_CP15_M)) {
        if (!(c->cp15_ctrl & ARM32_CP15_D)) {
            va &= 0x03FFFFFFu;
        }
        *pa_out = va;
        if (perm_out) *perm_out = 3;
        return true;
    }

    uint32_t l1_addr = (c->cp15_ttb & 0xFFFFC000u) | ((va >> 20) << 2);
    uint32_t l1 = c->bus.read32(c->bus.ctx, l1_addr);
    uint32_t domain = (l1 >> 5) & 0x0Fu;
    uint32_t dom_acc = (c->cp15_dacr >> (domain * 2)) & 3u;
    uint32_t l1_type = l1 & 3u;

    if (l1_type == 0 || l1_type == 3) {
        if (record_fault) {
            c->cp15_fsr = (domain << 4) | 0x05u; /* Section translation fault */
            c->cp15_far = va;
        }
        return false;
    }

    if (l1_type == 2) {
        /* 1 MB Section */
        if (dom_acc == 0 || dom_acc == 2) {
            if (record_fault) {
                c->cp15_fsr = (domain << 4) | 0x09u; /* Section domain fault */
                c->cp15_far = va;
            }
            return false;
        }
        uint32_t ap = (l1 >> 10) & 3u;
        bool rd_ok = (dom_acc == 3) || ap_check(ap, user, false, c->cp15_ctrl);
        bool wr_ok = (dom_acc == 3) || ap_check(ap, user, true, c->cp15_ctrl);
        if ((write && !wr_ok) || (!write && !rd_ok)) {
            if (record_fault) {
                c->cp15_fsr = (domain << 4) | 0x0Du; /* Section permission fault */
                c->cp15_far = va;
            }
            return false;
        }
        *pa_out = (l1 & 0xFFF00000u) | (va & 0x000FFFFFu);
        if (perm_out) *perm_out = (uint8_t)((rd_ok ? 1 : 0) | (wr_ok ? 2 : 0));
        return true;
    }

    /* l1_type == 1: Coarse Page Table (256 x 4 KB entries) */
    if (dom_acc == 0 || dom_acc == 2) {
        if (record_fault) {
            c->cp15_fsr = (domain << 4) | 0x0Bu; /* Page domain fault */
            c->cp15_far = va;
        }
        return false;
    }

    uint32_t l2_addr = (l1 & 0xFFFFFC00u) | (((va >> 12) & 0xFFu) << 2);
    uint32_t l2 = c->bus.read32(c->bus.ctx, l2_addr);
    uint32_t l2_type = l2 & 3u;

    if (l2_type == 0 || l2_type == 3) {
        if (record_fault) {
            c->cp15_fsr = (domain << 4) | 0x07u; /* Page translation fault */
            c->cp15_far = va;
        }
        return false;
    }

    uint32_t sub = (l2_type == 1) ? ((va >> 14) & 3u) : ((va >> 10) & 3u);
    uint32_t ap = (l2 >> (4 + sub * 2)) & 3u;
    bool rd_ok = (dom_acc == 3) || ap_check(ap, user, false, c->cp15_ctrl);
    bool wr_ok = (dom_acc == 3) || ap_check(ap, user, true, c->cp15_ctrl);
    if ((write && !wr_ok) || (!write && !rd_ok)) {
        if (record_fault) {
            c->cp15_fsr = (domain << 4) | 0x0Fu; /* Page permission fault */
            c->cp15_far = va;
        }
        return false;
    }

    if (l2_type == 1) {
        *pa_out = (l2 & 0xFFFF0000u) | (va & 0x0000FFFFu);
    } else {
        *pa_out = (l2 & 0xFFFFF000u) | (va & 0x00000FFFu);
    }
    if (perm_out) *perm_out = (uint8_t)((rd_ok ? 1 : 0) | (wr_ok ? 2 : 0));
    return true;
}

bool arm32_translate(arm32_t *cpu, uint32_t va, bool write, bool user, uint32_t *pa_out)
{
    return mmu_walk(cpu, va, write, user, false, pa_out, NULL);
}

static inline bool mem_resolve(arm32_t *c, uint32_t va, bool write, bool user,
                               uint32_t *pa_out, uint8_t **host_out)
{
    uint32_t tag = (va & ~0xFFFu) | (uint32_t)user;
    arm32_tlb_t *t = &c->tlb[(va >> 12) & ARM32_TLB_MASK];
    uint8_t need = write ? 2u : 1u;
    if (t->gen == c->tlb_gen && t->tag == tag && (t->perm & need)) {
        *pa_out = t->pa_base | (va & 0xFFFu);
        if (host_out) {
            *host_out = t->host ? (t->host + (va & 0xFFFu)) : NULL;
        }
        return true;
    }

    uint32_t pa = 0;
    uint8_t perm = 0;
    if (!mmu_walk(c, va, write, user, true, &pa, &perm)) {
        return false;
    }

    uint8_t *hp = c->bus.fast_page ? c->bus.fast_page(c->bus.ctx, pa & ~0xFFFu, write) : NULL;
    t->tag = tag;
    t->gen = c->tlb_gen;
    t->pa_base = pa & ~0xFFFu;
    t->host = (write || (perm & 2)) ? (c->bus.fast_page ? c->bus.fast_page(c->bus.ctx, pa & ~0xFFFu, true) : NULL)
                                    : hp;
    t->perm = perm;
    if (!write && !t->host && hp) {
        /* Read-only fast page (ROM): cache for reads only */
        t->host = hp;
        t->perm &= ~2u;
    }
    *pa_out = pa;
    if (host_out) {
        *host_out = hp ? (hp + (va & 0xFFFu)) : NULL;
    }
    return true;
}

static inline uint32_t le32_get(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void le32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t ror32(uint32_t v, unsigned n)
{
    n &= 31u;
    return n ? (v >> n) | (v << (32u - n)) : v;
}

static bool mem_read32(arm32_t *c, uint32_t va, bool user, uint32_t *val)
{
    uint32_t pa = 0;
    uint8_t *hp = NULL;
    uint32_t aligned = va & ~3u;
    if (!mem_resolve(c, aligned, false, user, &pa, &hp)) {
        return false;
    }
    uint32_t w = hp ? le32_get(hp) : c->bus.read32(c->bus.ctx, pa);
    *val = (va & 3u) ? ror32(w, (va & 3u) * 8u) : w;
    return true;
}

static bool mem_read8(arm32_t *c, uint32_t va, bool user, uint8_t *val)
{
    uint32_t pa = 0;
    uint8_t *hp = NULL;
    if (!mem_resolve(c, va, false, user, &pa, &hp)) {
        return false;
    }
    *val = hp ? *hp : c->bus.read8(c->bus.ctx, pa);
    return true;
}

static bool mem_write32(arm32_t *c, uint32_t va, bool user, uint32_t val)
{
    uint32_t pa = 0;
    uint8_t *hp = NULL;
    uint32_t aligned = va & ~3u;
    if (!mem_resolve(c, aligned, true, user, &pa, &hp)) {
        return false;
    }
    if (hp) {
        le32_put(hp, val);
    } else {
        c->bus.write32(c->bus.ctx, pa, val);
    }
    return true;
}

static bool mem_write8(arm32_t *c, uint32_t va, bool user, uint8_t val)
{
    uint32_t pa = 0;
    uint8_t *hp = NULL;
    if (!mem_resolve(c, va, true, user, &pa, &hp)) {
        return false;
    }
    if (hp) {
        *hp = val;
    } else {
        c->bus.write8(c->bus.ctx, pa, val);
    }
    return true;
}

/* ---- Exceptions ---- */

static void take_exception(arm32_t *c, uint32_t vec, uint32_t target_mode, uint32_t lr_val, bool set_f)
{
    uint32_t old_cpsr = c->cpsr;
    uint32_t new_mode = (c->cp15_ctrl & ARM32_CP15_P) ? (target_mode | 0x10u) : (target_mode & 0x03u);
    if (!(c->cp15_ctrl & ARM32_CP15_P) && (target_mode == ARM32_MODE_ABT32 || target_mode == ARM32_MODE_UND32)) {
        new_mode = ARM32_MODE_SVC26;
    }
    uint32_t nc = (old_cpsr & ~ARM32_MODE_MASK) | new_mode | ARM32_I | (set_f ? ARM32_F : 0u);
    switch_mode(c, nc);
    c->spsr = old_cpsr;
    c->r[14] = mode_is_32(nc) ? lr_val : ((old_cpsr & ARM32_FLAGS) |
                                          ((old_cpsr & ARM32_I) ? 0x08000000u : 0u) |
                                          ((old_cpsr & ARM32_F) ? 0x04000000u : 0u) |
                                          (old_cpsr & 0x03u) |
                                          (lr_val & 0x03FFFFFCu));
    c->r[15] = vec;
}

/* ---- Barrel Shifter ---- */

static uint32_t shift_op(const arm32_t *c, uint32_t insn, uint32_t pc_plus_8, bool *carry_out)
{
    bool carry = (c->cpsr & ARM32_C) != 0;
    if (insn & (1u << 25)) {
        uint32_t imm = insn & 0xFFu;
        uint32_t rot = ((insn >> 8) & 0x0Fu) * 2u;
        uint32_t res = rot ? ror32(imm, rot) : imm;
        if (rot) carry = (res >> 31) != 0;
        *carry_out = carry;
        return res;
    }

    uint32_t rm_idx = insn & 0x0Fu;
    uint32_t stype = (insn >> 5) & 3u;
    uint32_t val;
    uint32_t amt;

    if (insn & (1u << 4)) {
        /* Register shift */
        val = (rm_idx == 15) ? read_pc_operand(c, pc_plus_8 + 4u) : c->r[rm_idx];
        uint32_t rs_idx = (insn >> 8) & 0x0Fu;
        amt = c->r[rs_idx] & 0xFFu;
        if (amt == 0) {
            *carry_out = carry;
            return val;
        }
        switch (stype) {
        case 0: /* LSL */
            if (amt < 32) { carry = (val >> (32 - amt)) & 1; val <<= amt; }
            else if (amt == 32) { carry = val & 1; val = 0; }
            else { carry = false; val = 0; }
            break;
        case 1: /* LSR */
            if (amt < 32) { carry = (val >> (amt - 1)) & 1; val >>= amt; }
            else if (amt == 32) { carry = (val >> 31) & 1; val = 0; }
            else { carry = false; val = 0; }
            break;
        case 2: /* ASR */
            if (amt < 32) { carry = (val >> (amt - 1)) & 1; val = (uint32_t)((int32_t)val >> amt); }
            else { carry = (val >> 31) & 1; val = carry ? 0xFFFFFFFFu : 0u; }
            break;
        default: /* ROR */
            amt &= 31u;
            if (amt == 0) { carry = (val >> 31) & 1; }
            else { val = ror32(val, amt); carry = (val >> 31) & 1; }
            break;
        }
        *carry_out = carry;
        return val;
    }

    /* Immediate shift */
    val = (rm_idx == 15) ? read_pc_operand(c, pc_plus_8) : c->r[rm_idx];
    amt = (insn >> 7) & 0x1Fu;
    switch (stype) {
    case 0: /* LSL */
        if (amt > 0) { carry = (val >> (32 - amt)) & 1; val <<= amt; }
        break;
    case 1: /* LSR */
        if (amt == 0) { carry = (val >> 31) & 1; val = 0; }
        else { carry = (val >> (amt - 1)) & 1; val >>= amt; }
        break;
    case 2: /* ASR */
        if (amt == 0) { carry = (val >> 31) & 1; val = carry ? 0xFFFFFFFFu : 0u; }
        else { carry = (val >> (amt - 1)) & 1; val = (uint32_t)((int32_t)val >> amt); }
        break;
    default: /* ROR / RRX */
        if (amt == 0) {
            bool new_c = (val & 1u) != 0;
            val = (val >> 1) | (carry ? 0x80000000u : 0u);
            carry = new_c;
        } else {
            val = ror32(val, amt);
            carry = (val >> 31) & 1;
        }
        break;
    }
    *carry_out = carry;
    return val;
}

static inline void set_nz(arm32_t *c, uint32_t res)
{
    c->cpsr = (c->cpsr & ~(ARM32_N | ARM32_Z)) |
              (res & ARM32_N) | (res == 0 ? ARM32_Z : 0u);
}

static inline uint32_t add_flags(arm32_t *c, uint32_t a, uint32_t b, uint32_t cin, bool set_f)
{
    uint64_t sum = (uint64_t)a + (uint64_t)b + (uint64_t)cin;
    uint32_t res = (uint32_t)sum;
    if (set_f) {
        uint32_t flags = (res & ARM32_N) |
                         (res == 0 ? ARM32_Z : 0u) |
                         (sum > 0xFFFFFFFFULL ? ARM32_C : 0u) |
                         (((~(a ^ b) & (a ^ res)) & 0x80000000u) ? ARM32_V : 0u);
        c->cpsr = (c->cpsr & ~ARM32_FLAGS) | flags;
    }
    return res;
}

static inline uint32_t sub_flags(arm32_t *c, uint32_t a, uint32_t b, uint32_t cin, bool set_f)
{
    return add_flags(c, a, ~b, cin, set_f);
}

/* ---- CP15 MCR / MRC ---- */

static void exec_cp15(arm32_t *c, uint32_t insn)
{
    bool is_mrc = (insn & (1u << 20)) != 0;
    uint32_t crn = (insn >> 16) & 0x0Fu;
    uint32_t rd  = (insn >> 12) & 0x0Fu;

    if (is_mrc) {
        uint32_t val = 0;
        switch (crn) {
        case 0: val = c->cpu_id; break;
        case 1: val = c->cp15_ctrl; break;
        case 2: val = c->cp15_ttb; break;
        case 3: val = c->cp15_dacr; break;
        case 5: val = c->cp15_fsr; break;
        case 6: val = c->cp15_far; break;
        default: val = 0; break;
        }
        if (rd == 15) {
            c->cpsr = (c->cpsr & ~ARM32_FLAGS) | (val & ARM32_FLAGS);
        } else {
            c->r[rd] = val;
        }
    } else {
        uint32_t val = c->r[rd];
        switch (crn) {
        case 1:
            /* ARM610/710 control register: bits 6..4 default, 0x70 reserved/writable */
            c->cp15_ctrl = (val & 0x03FFu);
            arm32_tlb_flush(c);
            break;
        case 2:
            c->cp15_ttb = val & 0xFFFFC000u;
            arm32_tlb_flush(c);
            break;
        case 3:
            c->cp15_dacr = val;
            arm32_tlb_flush(c);
            break;
        case 5: /* Flush TLB */
        case 6: /* Purge TLB entry */
            arm32_tlb_flush(c);
            break;
        case 7: /* Flush IDC */
            break;
        default:
            break;
        }
    }
}

/* ---- Instruction Execution ---- */

static void exec_insn(arm32_t *c, uint32_t pc, uint32_t insn)
{
    uint32_t pc8 = pc + 8u;
    uint32_t op_class = (insn >> 25) & 7u;

    /* Branch / Branch with Link */
    if (op_class == 5) {
        int32_t off = (int32_t)(insn << 8) >> 6;
        if (insn & (1u << 24)) {
            c->r[14] = mode_is_32(c->cpsr) ? (pc + 4u) : pack_r15_26(c, pc + 4u);
        }
        uint32_t dst = pc8 + (uint32_t)off;
        c->r[15] = mode_is_32(c->cpsr) ? (dst & ~3u) : (dst & 0x03FFFFFCu);
        c->left -= 2;
        return;
    }

    /* Software Interrupt (SWI) */
    if ((insn & 0x0F000000u) == 0x0F000000u) {
        take_exception(c, ARM32_VEC_SWI, ARM32_MODE_SVC32, pc + 4u, false);
        c->left -= 2;
        return;
    }

    /* Coprocessor (CP15 or external) */
    if (op_class == 6 || op_class == 7) {
        uint32_t cp = (insn >> 8) & 0x0Fu;
        if (cp == 15 && (insn & 0x0F000010u) == 0x0E000010u) {
            if (!mode_is_user(c->cpsr)) {
                exec_cp15(c, insn);
            } else {
                take_exception(c, ARM32_VEC_UND, ARM32_MODE_UND32, pc + 4u, false);
            }
            return;
        }
        if (c->bus.coprocessor && c->bus.coprocessor(c->bus.ctx, c, insn)) {
            return;
        }
        take_exception(c, ARM32_VEC_UND, ARM32_MODE_UND32, pc + 4u, false);
        return;
    }

    /* Block Data Transfer (LDM / STM) */
    if (op_class == 4) {
        bool p = (insn & (1u << 24)) != 0;
        bool u = (insn & (1u << 23)) != 0;
        bool s = (insn & (1u << 22)) != 0;
        bool w = (insn & (1u << 21)) != 0;
        bool l = (insn & (1u << 20)) != 0;
        uint32_t rn = (insn >> 16) & 0x0Fu;
        uint32_t list = insn & 0xFFFFu;

        int count = 0;
        for (int i = 0; i < 16; i++) {
            if (list & (1u << i)) count++;
        }
        uint32_t base = (rn == 15) ? (pc8 & (mode_is_32(c->cpsr) ? ~3u : 0x03FFFFFCu)) : c->r[rn];
        uint32_t addr = u ? (p ? base + 4u : base) : (p ? base - (uint32_t)count * 4u : base - (uint32_t)count * 4u + 4u);
        uint32_t new_base = u ? (base + (uint32_t)count * 4u) : (base - (uint32_t)count * 4u);
        bool user = mode_is_user(c->cpsr);
        bool user_bank = s && (!l || !(list & 0x8000u)) && !user;
        uint32_t saved_cpsr = c->cpsr;
        if (user_bank) {
            switch_mode(c, (saved_cpsr & ~0x0Fu));
        }

        bool aborted = false;
        if (l) {
            uint32_t pc_val = 0;
            bool load_pc = false;
            for (int i = 0; i < 16; i++) {
                if (!(list & (1u << i))) continue;
                uint32_t v = 0;
                if (!mem_read32(c, addr, user, &v)) {
                    aborted = true;
                    break;
                }
                if (i == 15) {
                    pc_val = v;
                    load_pc = true;
                } else {
                    c->r[i] = v;
                }
                addr += 4u;
            }
            if (user_bank) {
                switch_mode(c, saved_cpsr);
            }
            if (aborted) {
                if (w && (c->cp15_ctrl & ARM32_CP15_L) && rn != 15) {
                    c->r[rn] = base;
                }
                take_exception(c, ARM32_VEC_DABT, ARM32_MODE_ABT32, pc + 8u, false);
                return;
            }
            if (w && !(list & (1u << rn)) && rn != 15) {
                c->r[rn] = new_base;
            }
            if (load_pc) {
                if (s) {
                    if (mode_is_32(c->cpsr)) {
                        if (!mode_is_user(c->cpsr)) {
                            switch_mode(c, c->spsr);
                        }
                    } else {
                        set_psr_26(c, pc_val, true);
                    }
                }
                c->r[15] = mode_is_32(c->cpsr) ? (pc_val & ~3u) : (pc_val & 0x03FFFFFCu);
            }
        } else {
            bool first = true;
            for (int i = 0; i < 16; i++) {
                if (!(list & (1u << i))) continue;
                uint32_t v = (i == 15) ? read_pc_operand(c, pc + 12u) : c->r[i];
                if (!mem_write32(c, addr, user, v)) {
                    aborted = true;
                    break;
                }
                if (first && w && rn != 15 && !user_bank) {
                    c->r[rn] = new_base;
                }
                first = false;
                addr += 4u;
            }
            if (user_bank) {
                switch_mode(c, saved_cpsr);
            }
            if (aborted) {
                if (w && (c->cp15_ctrl & ARM32_CP15_L) && rn != 15) {
                    c->r[rn] = base;
                }
                take_exception(c, ARM32_VEC_DABT, ARM32_MODE_ABT32, pc + 8u, false);
                return;
            }
            if (w && rn != 15) {
                c->r[rn] = new_base;
            }
        }
        c->left -= count;
        return;
    }

    /* Single Data Transfer (LDR / STR / LDRB / STRB) */
    if (op_class == 2 || op_class == 3) {
        if (op_class == 3 && (insn & (1u << 4))) {
            take_exception(c, ARM32_VEC_UND, ARM32_MODE_UND32, pc + 4u, false);
            return;
        }
        bool p = (insn & (1u << 24)) != 0;
        bool u = (insn & (1u << 23)) != 0;
        bool b = (insn & (1u << 22)) != 0;
        bool w = (insn & (1u << 21)) != 0;
        bool l = (insn & (1u << 20)) != 0;
        uint32_t rn = (insn >> 16) & 0x0Fu;
        uint32_t rd = (insn >> 12) & 0x0Fu;

        uint32_t off;
        if (op_class == 2) {
            off = insn & 0xFFFu;
        } else {
            bool dummy_c = false;
            off = shift_op(c, insn & ~(1u << 25), pc8, &dummy_c);
        }

        uint32_t base = (rn == 15) ? (pc8 & (mode_is_32(c->cpsr) ? ~3u : 0x03FFFFFCu)) : c->r[rn];
        uint32_t new_base = u ? (base + off) : (base - off);
        uint32_t addr = p ? new_base : base;
        bool user = mode_is_user(c->cpsr) || (!p && w);

        if (l) {
            uint32_t val = 0;
            bool ok;
            if (b) {
                uint8_t bv = 0;
                ok = mem_read8(c, addr, user, &bv);
                val = bv;
            } else {
                ok = mem_read32(c, addr, user, &val);
            }
            if (!ok) {
                take_exception(c, ARM32_VEC_DABT, ARM32_MODE_ABT32, pc + 8u, false);
                return;
            }
            if ((!p || w) && rn != 15 && rn != rd) {
                c->r[rn] = new_base;
            }
            if (rd == 15) {
                c->r[15] = mode_is_32(c->cpsr) ? (val & ~3u) : (val & 0x03FFFFFCu);
            } else {
                c->r[rd] = val;
            }
        } else {
            uint32_t val = (rd == 15) ? read_pc_operand(c, pc + 12u) : c->r[rd];
            bool ok = b ? mem_write8(c, addr, user, (uint8_t)val)
                        : mem_write32(c, addr, user, val);
            if (!ok) {
                take_exception(c, ARM32_VEC_DABT, ARM32_MODE_ABT32, pc + 8u, false);
                return;
            }
            if ((!p || w) && rn != 15) {
                c->r[rn] = new_base;
            }
        }
        c->left -= 1;
        return;
    }

    /* Multiply (MUL / MLA) */
    if ((insn & 0x0FC000F0u) == 0x00000090u) {
        uint32_t rd = (insn >> 16) & 0x0Fu;
        uint32_t rn = (insn >> 12) & 0x0Fu;
        uint32_t rs = (insn >> 8) & 0x0Fu;
        uint32_t rm = insn & 0x0Fu;
        uint32_t res = c->r[rm] * c->r[rs];
        if (insn & (1u << 21)) {
            res += c->r[rn];
        }
        if (rd != 15) {
            c->r[rd] = res;
        }
        if (insn & (1u << 20)) {
            set_nz(c, res);
        }
        c->left -= 4;
        return;
    }

    /* Single Data Swap (SWP / SWPB) */
    if ((insn & 0x0FB00FF0u) == 0x01000090u) {
        bool b = (insn & (1u << 22)) != 0;
        uint32_t rn = (insn >> 16) & 0x0Fu;
        uint32_t rd = (insn >> 12) & 0x0Fu;
        uint32_t rm = insn & 0x0Fu;
        uint32_t addr = c->r[rn];
        bool user = mode_is_user(c->cpsr);
        if (b) {
            uint8_t oldv = 0;
            if (!mem_read8(c, addr, user, &oldv) || !mem_write8(c, addr, user, (uint8_t)c->r[rm])) {
                take_exception(c, ARM32_VEC_DABT, ARM32_MODE_ABT32, pc + 8u, false);
                return;
            }
            if (rd != 15) c->r[rd] = oldv;
        } else {
            uint32_t oldv = 0;
            if (!mem_read32(c, addr, user, &oldv) || !mem_write32(c, addr, user, c->r[rm])) {
                take_exception(c, ARM32_VEC_DABT, ARM32_MODE_ABT32, pc + 8u, false);
                return;
            }
            if (rd != 15) c->r[rd] = oldv;
        }
        c->left -= 2;
        return;
    }

    /* MRS (Transfer PSR to Register) */
    if ((insn & 0x0FBF0FFFu) == 0x010F0000u) {
        bool use_spsr = (insn & (1u << 22)) != 0;
        uint32_t rd = (insn >> 12) & 0x0Fu;
        if (rd != 15) {
            c->r[rd] = (use_spsr && !mode_is_user(c->cpsr)) ? c->spsr : c->cpsr;
        }
        return;
    }

    /* MSR (Transfer Register or Immediate to PSR) */
    if ((insn & 0x0DB0F000u) == 0x0120F000u &&
        ((insn & (1u << 25)) || (insn & 0x00000FF0u) == 0)) {
        bool use_spsr = (insn & (1u << 22)) != 0;
        bool full = (insn & (1u << 16)) != 0;
        uint32_t val;
        if (insn & (1u << 25)) {
            uint32_t imm = insn & 0xFFu;
            uint32_t rot = ((insn >> 8) & 0x0Fu) * 2u;
            val = ror32(imm, rot);
        } else {
            val = c->r[insn & 0x0Fu];
        }
        uint32_t mask = (insn & (1u << 19)) ? ARM32_FLAGS : 0u;
        if (full && !mode_is_user(c->cpsr)) {
            mask |= ARM32_I | ARM32_F | ARM32_MODE_MASK;
        }
        if (use_spsr) {
            if (!mode_is_user(c->cpsr)) {
                c->spsr = (c->spsr & ~mask) | (val & mask);
            }
        } else {
            uint32_t nc = (c->cpsr & ~mask) | (val & mask);
            switch_mode(c, nc);
        }
        return;
    }

    /* Data Processing (AND..MVN) */
    uint32_t opcode = (insn >> 21) & 0x0Fu;
    bool s = (insn & (1u << 20)) != 0;
    uint32_t rn = (insn >> 16) & 0x0Fu;
    uint32_t rd = (insn >> 12) & 0x0Fu;
    bool shift_carry = false;
    uint32_t op2 = shift_op(c, insn, pc8, &shift_carry);
    uint32_t op1 = (rn == 15) ? ((insn & (1u << 4)) && !(insn & (1u << 25))
                                 ? (pc + 12u) : pc8)
                              : c->r[rn];
    if (rn == 15 && !mode_is_32(c->cpsr)) {
        op1 &= 0x03FFFFFCu;
    }

    bool set_f = s && (rd != 15);
    uint32_t res = 0;
    bool write_rd = true;
    uint32_t cin = (c->cpsr & ARM32_C) ? 1u : 0u;

    switch (opcode) {
    case 0x0: res = op1 & op2; if (set_f) { set_nz(c, res); c->cpsr = (c->cpsr & ~ARM32_C) | (shift_carry ? ARM32_C : 0u); } break;
    case 0x1: res = op1 ^ op2; if (set_f) { set_nz(c, res); c->cpsr = (c->cpsr & ~ARM32_C) | (shift_carry ? ARM32_C : 0u); } break;
    case 0x2: res = sub_flags(c, op1, op2, 1u, set_f); break;
    case 0x3: res = sub_flags(c, op2, op1, 1u, set_f); break;
    case 0x4: res = add_flags(c, op1, op2, 0u, set_f); break;
    case 0x5: res = add_flags(c, op1, op2, cin, set_f); break;
    case 0x6: res = sub_flags(c, op1, op2, cin, set_f); break;
    case 0x7: res = sub_flags(c, op2, op1, cin, set_f); break;
    case 0x8: write_rd = false; res = op1 & op2; if (set_f) { set_nz(c, res); c->cpsr = (c->cpsr & ~ARM32_C) | (shift_carry ? ARM32_C : 0u); } break;
    case 0x9: write_rd = false; res = op1 ^ op2; if (set_f) { set_nz(c, res); c->cpsr = (c->cpsr & ~ARM32_C) | (shift_carry ? ARM32_C : 0u); } break;
    case 0xA: write_rd = false; res = sub_flags(c, op1, op2, 1u, set_f); break;
    case 0xB: write_rd = false; res = add_flags(c, op1, op2, 0u, set_f); break;
    case 0xC: res = op1 | op2; if (set_f) { set_nz(c, res); c->cpsr = (c->cpsr & ~ARM32_C) | (shift_carry ? ARM32_C : 0u); } break;
    case 0xD: res = op2;       if (set_f) { set_nz(c, res); c->cpsr = (c->cpsr & ~ARM32_C) | (shift_carry ? ARM32_C : 0u); } break;
    case 0xE: res = op1 & ~op2; if (set_f) { set_nz(c, res); c->cpsr = (c->cpsr & ~ARM32_C) | (shift_carry ? ARM32_C : 0u); } break;
    default:  res = ~op2;      if (set_f) { set_nz(c, res); c->cpsr = (c->cpsr & ~ARM32_C) | (shift_carry ? ARM32_C : 0u); } break;
    }

    if (rd == 15) {
        if (s) {
            if (mode_is_32(c->cpsr)) {
                if (write_rd && !mode_is_user(c->cpsr)) {
                    switch_mode(c, c->spsr);
                } else if (!write_rd && !(c->cp15_ctrl & ARM32_CP15_P)) {
                    c->cpsr = (c->cpsr & ~ARM32_FLAGS) | (res & ARM32_FLAGS);
                }
            } else {
                set_psr_26(c, res, true);
            }
        }
        if (write_rd) {
            c->r[15] = mode_is_32(c->cpsr) ? (res & ~3u) : (res & 0x03FFFFFCu);
        }
    } else if (write_rd) {
        c->r[rd] = res;
    }
}

/* ---- Public API ---- */

void arm32_init(arm32_t *cpu, uint32_t cpu_id, const arm32_bus_t *bus)
{
    memset(cpu, 0, sizeof(*cpu));
    cpu->cpu_id = cpu_id ? cpu_id : ARM32_ID_ARM610;
    cpu->bus = *bus;
    cpu->tlb_gen = 1;
    arm32_reset(cpu);
}

void arm32_reset(arm32_t *cpu)
{
    memset(cpu->r, 0, sizeof(cpu->r));
    memset(cpu->usr_r, 0, sizeof(cpu->usr_r));
    memset(cpu->fiq_r, 0, sizeof(cpu->fiq_r));
    memset(cpu->irq_r, 0, sizeof(cpu->irq_r));
    memset(cpu->svc_r, 0, sizeof(cpu->svc_r));
    memset(cpu->abt_r, 0, sizeof(cpu->abt_r));
    memset(cpu->und_r, 0, sizeof(cpu->und_r));
    memset(cpu->spsr_bank, 0, sizeof(cpu->spsr_bank));
    cpu->cpsr = ARM32_MODE_SVC26 | ARM32_I | ARM32_F;
    cpu->spsr = 0;
    cpu->cp15_ctrl = 0; /* ARM610 reset: Prog26, Data26, MMU off */
    cpu->cp15_ttb = 0;
    cpu->cp15_dacr = 0;
    cpu->cp15_fsr = 0;
    cpu->cp15_far = 0;
    arm32_tlb_flush(cpu);
}

void arm32_set_irq(arm32_t *cpu, bool on)
{
    cpu->irq_line = on;
}

void arm32_set_fiq(arm32_t *cpu, bool on)
{
    cpu->fiq_line = on;
}

int arm32_run(arm32_t *c, int cycles)
{
    c->left = cycles;
    while (c->left > 0) {
        if (c->fiq_line && !(c->cpsr & ARM32_F)) {
            take_exception(c, ARM32_VEC_FIQ, ARM32_MODE_FIQ32, c->r[15] + 4u, true);
            c->left -= 3;
            continue;
        }
        if (c->irq_line && !(c->cpsr & ARM32_I)) {
            take_exception(c, ARM32_VEC_IRQ, ARM32_MODE_IRQ32, c->r[15] + 4u, false);
            c->left -= 3;
            continue;
        }

        uint32_t pc = c->r[15];
        uint32_t insn = 0;
        if (!mem_read32(c, pc, mode_is_user(c->cpsr), &insn)) {
            take_exception(c, ARM32_VEC_PABT, ARM32_MODE_ABT32, pc + 4u, false);
            c->left -= 3;
            continue;
        }

        c->r[15] = mode_is_32(c->cpsr) ? (pc + 4u) : ((pc + 4u) & 0x03FFFFFCu);
        c->left -= 1;

        uint32_t cond = insn >> 28;
        if (cond_pass(cond, c->cpsr)) {
            exec_insn(c, pc, insn);
        }
    }
    int used = cycles - c->left;
    c->ticks += (uint64_t)used;
    return used;
}
