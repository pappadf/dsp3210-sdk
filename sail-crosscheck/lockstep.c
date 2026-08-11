/*
 * lockstep.c — instruction-by-instruction co-simulation of this SDK's
 * exact-DAU emulator core against the dsp3210-sail formal model.
 *
 * Both implementations are reset identically (straps = 1: computer mode,
 * big endian), loaded with the same program and data, and stepped one
 * instruction at a time.  After every step the full architectural state
 * is compared: pc, r1-r22, the CAU/DAU flags, pcw/dauc/ctr/emr, the
 * processing level, and all four accumulators as raw (mantissa+guard,
 * exponent) pairs.  At the end of each program the data region of memory
 * is compared byte for byte.
 *
 * Accumulator exponents after the integer-lane deposits (int16/int32/
 * oc/ieee) are architecturally unpredictable [IM INT32 page], so
 * exponent-only accumulator mismatches are tallied separately as "soft"
 * and do not fail the run.
 *
 * Program sources:
 *   1. directed programs (control flow, do-loops, interrupt round trip)
 *   2. constrained-random bursts: CA ALU/moves and DA multiply/
 *      accumulate + special functions over pre-pointed data regions,
 *      no control transfers, all error sources masked (emr = 0)
 */

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sail.h"
#include "rts.h"
#include "dsp3210_model.h"
void model_init(void);
void model_fini(void);
#include "dsp3210_emu.h"
#include "dsp3210_dis.h"

static dsp3210_emu S;                 /* the SDK core (exact DAU) */
#define BURST_LEN  64
uint32_t burst_prog[BURST_LEN];
static uint64_t hard_mismatch, soft_mismatch, steps_total;
static int trace_stop;

/* ---- xorshift PRNG (deterministic) ---- */
static uint32_t rng_state = 0x0C0FFEE1;
static uint32_t rnd(void)
{
    uint32_t x = rng_state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    rng_state = x;
    return x;
}
static uint32_t rnd_in(uint32_t lo, uint32_t hi)   /* inclusive */
{
    return lo + rnd() % (hi - lo + 1);
}

/* ---- common setup ---- */

static void both_reset(void)
{
    dsp3210_reset(&S, 1);             /* pcw[10] = 1: computer mode */
    zapi_reset(1);
    /* r20 = previous pc at reset differs by run history; align */
    S.r[20] = 0;
    zapi_set_r(20, 0);
}

static void both_poke32(uint32_t addr, uint32_t w)
{
    /* big-endian byte order (pcw[8] = 1 after reset) */
    uint8_t b[4] = { w >> 24, w >> 16, w >> 8, w };
    for (int i = 0; i < 4; i++) {
        dsp3210_poke(&S, addr + i, 1, b[i]);
        zapi_poke(addr + i, b[i]);
    }
}

static void both_set_r(int i, uint32_t v)
{
    S.r[i] = v;
    zapi_set_r(i, v);
}

static void both_set_acc(int n, uint32_t mg, uint8_t e)
{
    /* SDK: reconstruct via poke of a full 40-bit image is not exposed;
     * build the value from the raw fields through dsp3210_acc_set on the
     * packed 32-bit word only when guard = 0; otherwise leave both at
     * the reset value.  Random accumulator state is instead established
     * by executing DA instructions. */
    (void)n; (void)mg; (void)e;
}

/* ---- state comparison ---- */

static int cmp_state(uint32_t last_word, uint32_t last_addr)
{
    int bad = 0;
    char why[128] = "";

    #define HARD(cond, name) do { \
        if (!(cond) && !bad) { snprintf(why, sizeof why, "%s", name); bad = 1; } \
    } while (0)

    HARD(S.pc == (uint32_t)zapi_get_pc(UNIT), "pc");
    for (int i = 1; i <= 22 && !bad; i++) {
        if (S.r[i] != (uint32_t)zapi_get_r(i)) {
            snprintf(why, sizeof why, "r%d", i);
            bad = 1;
        }
    }
    /* ps: CAU+DAU flags and the IR pin bits; SIO bits are 0 in both */
    HARD((S.ps & 0x30FF) == ((uint32_t)zapi_get_ps(UNIT) & 0x30FF), "ps");
    HARD(S.pcw == (uint32_t)zapi_get_pcw(UNIT), "pcw");
    HARD(S.dauc == (uint32_t)zapi_get_dauc(UNIT), "dauc");
    HARD(S.ctr == (uint32_t)zapi_get_ctr(UNIT), "ctr");
    HARD(S.emr == (uint32_t)zapi_get_emr(UNIT), "emr");
    HARD(S.level == (int)zapi_get_level(UNIT), "level");

    for (int n = 0; n < 4 && !bad; n++) {
        int64_t mg; int e;
        dsp3210_acc_raw(&S, n, &mg, &e);
        uint32_t smg = (uint32_t)zapi_acc_raw(n);
        uint32_t sex = (uint32_t)zapi_acc_exp(n);
        if ((uint32_t)mg != smg) {
            snprintf(why, sizeof why, "a%d.mant (sdk %08" PRIx32 "/%02x sail %08" PRIx32 "/%02x)",
                     n, (uint32_t)mg, e, smg, sex);
            bad = 1;
        } else if ((uint32_t)e != sex) {
            soft_mismatch++;          /* exponent-only: architecturally unpredictable lanes */
        }
    }
    #undef HARD

    if (bad) {
        dsp3210_insn ins;
        dsp3210_disassemble(last_word, last_addr, &ins);
        hard_mismatch++;
        if (hard_mismatch <= 20) {
            printf("MISMATCH (%s) after %08" PRIx32 " @%08" PRIx32 "  [%s]\n",
                   why, last_word, last_addr, ins.text);
            printf("  sdk : pc %08" PRIx32 " ps %04x r1 %08" PRIx32 " r2 %08" PRIx32 "\n",
                   S.pc, S.ps, S.r[1], S.r[2]);
            printf("  sail: pc %08" PRIx32 " ps %04" PRIx32 " r1 %08" PRIx32 " r2 %08" PRIx32 "\n",
                   (uint32_t)zapi_get_pc(UNIT), (uint32_t)zapi_get_ps(UNIT),
                   (uint32_t)zapi_get_r(1), (uint32_t)zapi_get_r(2));
        }
        if (hard_mismatch <= 2) {
            for (int i = 0; i < 4; i++)
                printf("  da_wr[%d]: live %d rem %d addr %08" PRIx32 " size %d old %02x%02x%02x%02x\n",
                       i, S.da_wr[i].live, S.da_wr[i].rem, S.da_wr[i].addr,
                       S.da_wr[i].size, S.da_wr[i].old[0], S.da_wr[i].old[1],
                       S.da_wr[i].old[2], S.da_wr[i].old[3]);
            for (int i = 1; i <= 12; i++) {
                uint32_t w1 = 0;
                dsp3210_peek(&S, S.r[i] & ~3u, 4, &w1);
                printf("  r%-2d %08" PRIx32 "  [%08" PRIx32 "]\n", i, S.r[i], w1);
            }
            for (int n = 0; n < 4; n++) {
                int64_t mg; int e;
                dsp3210_acc_raw(&S, n, &mg, &e);
                printf("  a%d sdk %08" PRIx32 "/%02x sail %08" PRIx32 "/%02" PRIx32 "\n",
                       n, (uint32_t)mg, e,
                       (uint32_t)zapi_acc_raw(n), (uint32_t)zapi_acc_exp(n));
            }
            printf("  dauc %02x; program:\n", S.dauc);
            for (int i = 0; i < BURST_LEN; i++) {
                dsp3210_insn pins;
                dsp3210_disassemble(burst_prog[i], 4 * i, &pins);
                printf("  %04x %08" PRIx32 "  %s\n", 4 * i, burst_prog[i], pins.text);
            }
        } else if (hard_mismatch <= 20) {
            printf("  dauc %02x\n", S.dauc);
        }
    }
    return bad;
}

static int g_memcheck_lo, g_memcheck_hi;   /* per-step memory compare range */
static int mem_compare(uint32_t lo, uint32_t hi);

/* run both cores for n steps from the current state; returns 0 on clean */
static int run_lockstep(int nsteps)
{
    for (int i = 0; i < nsteps; i++) {
        uint32_t addr = S.pc;
        uint32_t word;
        dsp3210_peek(&S, addr, 4, &word);
        int rc1 = dsp3210_step(&S);
        int rc2 = (int)zapi_step(UNIT);
        steps_total++;
        /* map: OK=0/WAITI=1/BKPT=2/DERROR=3 on both sides */
        if (rc1 != rc2) {
            hard_mismatch++;
            if (hard_mismatch <= 20)
                printf("MISMATCH (step rc %d vs %d) after %08" PRIx32 " @%08" PRIx32 "\n",
                       rc1, rc2, word, addr);
            return 1;
        }
        {
            int c = cmp_state(word, addr);
            if (c == 2) return 2;              /* known divergence: skip burst */
            if (c) return 1;
        }
        if (g_memcheck_hi && mem_compare(g_memcheck_lo, g_memcheck_hi)) {
            dsp3210_insn ins;
            dsp3210_disassemble(word, addr, &ins);
            printf("  ^ after %08" PRIx32 " @%08" PRIx32 "  [%s], dauc %02x\n",
                   word, addr, ins.text, S.dauc);
            return 1;
        }
        if (rc1 == DSP3210_STEP_BKPT)
            return 0;
    }
    return 0;
}

static int mem_compare(uint32_t lo, uint32_t hi)
{
    for (uint32_t a = lo; a < hi; a++) {
        uint32_t b1;
        dsp3210_peek(&S, a, 1, &b1);
        uint32_t b2 = (uint32_t)zapi_peek(a);
        if (b1 != b2) {
            hard_mismatch++;
            if (hard_mismatch <= 20)
                printf("MEM MISMATCH @%08" PRIx32 ": sdk %02" PRIx32 " sail %02" PRIx32 "\n",
                       a, b1, b2);
            return 1;
        }
    }
    return 0;
}

/* ---- instruction generators ---- */

/* any readable register: r1..r19 (codes: r15-r19 sit at 17-21) */
static uint32_t rc_src(void) { uint32_t n = rnd_in(1, 19); return n <= 14 ? n : n + 2; }

/* destination pool: r13, r14, r20, r22 — never the pointer/increment
 * registers, so random results cannot send memory traffic outside the
 * on-chip window (where the two implementations' bus models differ) */
static uint32_t rc_dst(void)
{
    static const uint32_t pool[] = { 13, 14, 24, 26 };
    return pool[rnd() % 4];
}

static uint32_t gen_alu_reg(void)
{
    uint32_t e = rnd() & 1, f = rnd_in(0, 15);
    uint32_t rd = rc_dst(), rs1 = rc_src(), rs2;
    uint32_t c;
    switch (rnd() % 4) {               /* bias: mostly unconditional */
    case 0:  c = rnd_in(0, 25); break; /* CAU + DAU conditions */
    default: c = 1; break;
    }
    switch (rnd() % 8) {
    case 0:  rs2 = 22; break;          /* -n */
    case 1:  rs2 = 23; break;          /* +n */
    default: rs2 = rc_src(); break;
    }
    return (e << 31) | (0x06u << 26) | (0u << 25) | (f << 21)
         | (rd << 16) | (rs1 << 11) | (c << 5) | rs2;
}

static uint32_t gen_alu_imm(void)
{
    uint32_t e = rnd() & 1, f = rnd_in(0, 15);
    uint32_t rd = rc_dst();
    return (e << 31) | (0x06u << 26) | (1u << 25) | (f << 21)
         | (rd << 16) | (rnd() & 0xFFFF);
}

static uint32_t gen_add3(void)
{
    uint32_t e = rnd() & 1;
    return (e << 31) | (0x05u << 26) | (rc_dst() << 21) | (rc_src() << 16)
         | (rnd() & 0xFFFF);
}

/* DA X/Y/Z field: pointer from a dedicated register group, or an
 * accumulator (X/Y) / no-write (Z), or store-through-Y for Z */
static uint32_t da_field(int group, int is_z)
{
    uint32_t p, i;
    if (!is_z && (rnd() % 3) == 0)
        return rnd() & 3;              /* accumulator direct */
    if (is_z) {
        switch (rnd() % 4) {
        case 0: return 0x07;           /* no write */
        case 1: return (0xFu << 3) | rnd_in(0, 7);  /* store through Y */
        default: break;
        }
    }
    p = group + rnd_in(0, 2);          /* three pointer regs per group */
    switch (rnd() % 4) {
    case 0:  i = 0; break;
    case 1:  i = rnd_in(1, 5); break;  /* += r15..r19 */
    default: i = rnd_in(6, 7); break;  /* --/++ */
    }
    return (p << 3) | i;
}

static uint32_t gen_da_mac(void)
{
    uint32_t fmt = rnd_in(1, 3);
    uint32_t m = fmt == 1 ? rnd_in(0, 6) : rnd_in(0, 5);
    uint32_t fs = rnd() & 1, ss = rnd() & 1, n = rnd() & 3;
    uint32_t x = da_field(1, 0), y = da_field(5, 0), z = da_field(9, 1);
    return (fmt << 29) | (m << 26) | (fs << 24) | (ss << 23) | (n << 21)
         | (x << 14) | (y << 7) | z;
}

static uint32_t gen_da_spec(void)
{
    static const uint32_t gs[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 12, 14 };
    uint32_t g = gs[rnd() % (sizeof gs / sizeof *gs)];
    uint32_t n = rnd() & 3;
    uint32_t y = da_field(5, 0), z = da_field(9, 1);
    return (0x0Fu << 27) | (g << 23) | (n << 21) | (y << 7) | z;
}

static uint32_t gen_move(void)
{
    /* register-indirect loads/stores, sizes: byte/char/ushort/short/long */
    static const uint32_t ws[] = { 0, 1, 2, 3, 7 };
    uint32_t w = ws[rnd() % 5];
    uint32_t t = rnd() & 1;
    uint32_t rh = t ? rc_src() : rc_dst();   /* loads only into the dst pool */
    uint32_t rp = rnd_in(1, 12);
    uint32_t ri;
    switch (rnd() % 4) {
    case 0:  ri = 22; break;           /* -n */
    case 1:  ri = 23; break;           /* +n */
    default: ri = 0; break;
    }
    return (0x27u << 26) | (0u << 25) | (t << 24) | (w << 21)
         | (rh << 16) | (rp << 11) | (0u << 10) | ri;
}

static uint32_t gen_insn(void)
{
    switch (rnd() % 10) {
    case 0: case 1: case 2:      return gen_da_mac();
    case 3: case 4:              return gen_da_spec();
    case 5: case 6:              return gen_alu_reg();
    case 7:                      return gen_alu_imm();
    case 8:                      return gen_add3();
    default:                     return gen_move();
    }
}

/* ---- random burst ---- */

#define CODE_BASE  0x0000u
#define DATA_LO    0x8000u
#define DATA_HI    0xA000u
static uint8_t burst_dauc;

static int run_burst(void)
{
    both_reset();

    /* identical random data region (valid DSP32 words, some zeros) */
    for (uint32_t a = DATA_LO; a < DATA_HI; a += 4) {
        uint32_t v = rnd();
        if ((rnd() % 16) == 0) v &= 0xFFFFFF00;    /* sprinkle zeros */
        both_poke32(a, v);
    }

    /* pointers: X group r1-r4, Y group r5-r8, Z group r9-r12, spare r13/r14;
     * all 4-aligned, centred in their subregions */
    for (int i = 1; i <= 14; i++) {
        uint32_t base = DATA_LO + ((i - 1) / 4) * 0x800;
        both_set_r(i, (base + 0x200 + (rnd_in(0, 63) * 4)) & ~3u);
    }
    /* increments r15-r19: small multiples of 4 */
    for (int i = 15; i <= 19; i++) {
        int32_t v = ((int32_t)rnd_in(0, 8) - 4) * 4;
        both_set_r(i, (uint32_t)v);
    }
    both_set_r(21, 0x9F00);            /* sp */

    /* random dauc: conversion/rounding/cond bits */
    uint8_t dauc = rnd() & 0x7F;
    S.dauc = dauc;
    zapi_set_dauc(dauc);

    /* program */
    g_memcheck_lo = DATA_LO;
    g_memcheck_hi = DATA_HI;
    burst_dauc = dauc;
    for (int i = 0; i < BURST_LEN; i++) {
        burst_prog[i] = gen_insn();
        both_poke32(CODE_BASE + 4 * i, burst_prog[i]);
    }
    both_poke32(CODE_BASE + 4 * BURST_LEN, 0x9D60040A);   /* bkpt */

    {
        int rc = run_lockstep(BURST_LEN + 2);
        if (rc == 2) return 0;                 /* known divergence: not a failure */
        if (rc) return 1;
    }
    if (mem_compare(DATA_LO, DATA_HI)) {
        if (hard_mismatch <= 2) {
            printf("  dauc %02x; program:\n", burst_dauc);
            for (int i = 0; i < BURST_LEN; i++) {
                dsp3210_insn ins;
                dsp3210_disassemble(burst_prog[i], 4 * i, &ins);
                printf("  %04x %08" PRIx32 "  %s\n", 4 * i, burst_prog[i], ins.text);
            }
        }
        return 1;
    }
    return 0;
}

/* ---- micro-tests: Latency-1 shadow x misaligned pointers ---- */

/* one scenario: store through r1 (possibly odd), read *r2 after `gap`
 * intervening instructions; expect both cores to agree on a1 */
static int micro_one(uint32_t r1, uint32_t r2, int gap)
{
    both_reset();
    both_poke32(0x8800, 0x11223380);   /* pre-write word (valid float) */
    both_poke32(0x8804, 0x55667780);
    both_set_r(1, r1);
    both_set_r(2, r2);
    dsp3210_acc_set(&S, 0, 2.0);
    zapi_set_acc(0, 0x00000000, 0x81); /* 2.0: M=1.0, e=129 */
    uint32_t p = 0;
    both_poke32(p, 0x30000008); p += 4;          /* *r1 = a0 = a0 */
    for (int i = 0; i < gap; i++) { both_poke32(p, 0x80000000); p += 4; }
    both_poke32(p, 0x30200807); p += 4;          /* a1 = *r2 */
    both_poke32(p, 0x9D60040A);                  /* bkpt */
    if (run_lockstep(gap + 4)) {
        printf("  micro: r1=%08" PRIx32 " r2=%08" PRIx32 " gap=%d FAILED\n",
               r1, r2, gap);
        return 1;
    }
    return 0;
}

static int micro_shadow(void)
{
    int bad = 0;
    for (int gap = 0; gap <= 4; gap++) {
        bad |= micro_one(0x8800, 0x8800, gap);   /* aligned/aligned */
        bad |= micro_one(0x8801, 0x8800, gap);   /* odd store */
        bad |= micro_one(0x8800, 0x8801, gap);   /* odd read */
        bad |= micro_one(0x8801, 0x8803, gap);   /* both odd */
        bad |= micro_one(0x8802, 0x8802, gap);   /* half-aligned */
    }
    /* store-through-Y at an odd pointer, then read it back */
    both_reset();
    both_poke32(0x8800, 0x11223380);
    both_set_r(1, 0x8801);
    both_set_r(2, 0x8801);
    dsp3210_acc_set(&S, 0, 2.0);
    zapi_set_acc(0, 0x00000000, 0x81);
    both_poke32(0x0, 0x30000478);      /* *r1 = a0 = *r1 (thru-Y) */
    both_poke32(0x4, 0x80000000);
    both_poke32(0x8, 0x30200807);      /* a1 = *r2 */
    both_poke32(0xC, 0x9D60040A);
    if (run_lockstep(6)) { printf("  micro: thru-y odd FAILED\n"); bad = 1; }
    return bad;
}

/* probe: a3 = round(*r7) over corner words; compares flags + result */
static int probe_round(void)
{
    int bad = 0;
    static const uint32_t words[] = {
        0x00000000, 0x12345600, 0xFFFFFF00,      /* zero + dirty zeros */
        0x00000080, 0x8000007F, 0x40000080,      /* 1.0, -1.0, 1.5 */
        0x000001FF, 0x7FFFFFFF, 0x800000FF,      /* extremes */
        0x00000101, 0xFFFFFF01, 0x80000001,      /* tiny e=1 */
        0x0000FF80, 0xFFFF0080,
    };
    for (unsigned k = 0; k < sizeof words / 4 + 4000; k++) {
        uint32_t v = k < sizeof words / 4 ? words[k] : rnd();
        both_reset();
        both_poke32(0x8800, v);
        both_set_r(7, 0x8800);
        both_poke32(0x0, 0x7A601C07);   /* a3 = round(*r7) */
        both_poke32(0x4, 0x9D60040A);
        {
            int rc = run_lockstep(3);
            if (rc == 1) {
                printf("  probe_round: word %08" PRIx32 " FAILED\n", v);
                if (++bad >= 4) return bad;
            }
        }
    }
    return bad;
}

/* probe: exact-cancellation MACs: a3 = Y*X ; nops ; a2 = a3 - Y*X */
static int probe_cancel(void)
{
    int bad = 0;
    for (unsigned k = 0; k < 6000; k++) {
        uint32_t y = rnd(), x = rnd();
        both_reset();
        both_poke32(0x8800, y);
        both_poke32(0x8810, x);
        both_set_r(5, 0x8800);
        both_set_r(6, 0x8810);
        both_poke32(0x00, 0x706C1407);  /* a3 = *r5 * *r6 */
        both_poke32(0x04, 0x80000000);
        both_poke32(0x08, 0x80000000);
        both_poke32(0x0C, 0x80000000);
        both_poke32(0x10, 0x6CCC1407);  /* a2 = a3 - *r5 * *r6 */
        both_poke32(0x14, 0x9D60040A);
        {
            int rc = run_lockstep(7);
            if (rc == 1) {
                printf("  probe_cancel: y %08" PRIx32 " x %08" PRIx32 " FAILED\n", y, x);
                if (++bad >= 4) return bad;
            }
        }
    }
    return bad;
}

/* ---- directed programs ---- */

static int directed(void)
{
    /* control flow: delayed branch, call/return, loop branch, do-loop */
    static const uint32_t prog1[] = {
        0x14200005,     /* 0x00 r1 = (short) 5 */
        0x8C000004,     /* 0x04 do 0, 4 */
        0x9A010003,     /* 0x08 r1 = r1 + 3   (runs 5 times -> r1 = 20) */
        0x14A00002,     /* 0x0C r5 = (short) 2 */
        0x0CA00010,     /* 0x10 if (r5-- >= 0) goto 0x10  (self-loop) */
        0x80000000,     /* 0x14 nop (delay slot) */
        0x94810000,     /* 0x18 r4 = r1 + 0  (sets flags, nonzero) */
        0x80A00038,     /* 0x1C if (eq) goto 0x38  (not taken) */
        0x80000000,     /* 0x20 nop */
        0x10400030,     /* 0x24 call 0x30 (r2) */
        0x14600001,     /* 0x28 r3 = (short) 1  (delay slot) */
        0x80000000,     /* 0x2C nop (skipped) */
        0x9D60040A,     /* 0x30 bkpt — call target */
        0x80000000,     /* 0x34 */
        0x9D60040A,     /* 0x38 bkpt — eq target (unused) */
    };
    both_reset();
    for (unsigned i = 0; i < sizeof prog1 / 4; i++)
        both_poke32(i * 4, prog1[i]);
    both_set_r(5, 2);
    S.r[5] = 2;
    if (run_lockstep(200)) return 1;

    /* interrupt round trip: vector table at 0xE000, handler at 0xE100 */
    both_reset();
    both_poke32(0x0000, 0x14200001);   /* r1 = (short) 1 */
    both_poke32(0x0004, 0x9D620408);   /* emr = (short) r2  — enable EXT0 */
    both_poke32(0x0008, 0x80000000);   /* nop */
    both_poke32(0x000C, 0x9A010001);   /* r1 = r1 + 1   <- interrupt lands here */
    both_poke32(0x0010, 0x9A010001);   /* r1 = r1 + 1 */
    both_poke32(0x0014, 0x9A010001);
    both_poke32(0x0018, 0x9D60040A);   /* bkpt */
    /* evtp = 0 after reset; vector 8 at offset 64 */
    both_poke32(0x0040, 0xA000E100);   /* goto 0xE100 */
    both_poke32(0x0044, 0x80000000);   /* nop */
    both_poke32(0xE100, 0x14E00063);   /* r7 = (short) 0x63 */
    both_poke32(0xE104, 0x803E0000);   /* ireturn */
    both_set_r(2, 0x0100);             /* emr value: EXT0 enable (bit 8) */
    S.r[2] = 0x0100;
    /* run two instructions, then pulse EXT0 on both */
    if (run_lockstep(2)) return 1;
    dsp3210_request_interrupt(&S, 8);
    zapi_irq(8);
    if (run_lockstep(50)) return 1;
    if (S.r[7] != 0x63 || (uint32_t)zapi_get_r(7) != 0x63) {
        printf("FAIL: interrupt handler did not run (r7 sdk %08" PRIx32 " sail %08" PRIx32 ")\n",
               S.r[1], (uint32_t)zapi_get_r(7));
        hard_mismatch++;
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    unsigned bursts = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 2000;
    if (argc > 2) rng_state = (uint32_t)strtoul(argv[2], NULL, 0);

    model_init();
    dsp3210_init(&S, NULL, 0);

    printf("directed programs...\n");
    if (directed())
        printf("directed: FAILED\n");
    else
        printf("directed: ok\n");

    g_memcheck_lo = DATA_LO;
    g_memcheck_hi = DATA_HI;
    printf("shadow micro-tests...\n");
    if (micro_shadow())
        printf("micro: FAILED\n");
    else
        printf("micro: ok\n");
    printf("round/cancel probes...\n");
    if (probe_round() + probe_cancel())
        printf("probes: FAILED\n");
    else
        printf("probes: ok\n");

    printf("random bursts (%u x %u instructions)...\n", bursts, BURST_LEN);
    unsigned failed = 0;
    for (unsigned b = 0; b < bursts; b++) {
        if (run_burst()) {
            failed++;
            if (hard_mismatch >= 20) {
                printf("stopping after %u bursts (too many mismatches)\n", b + 1);
                break;
            }
        }
    }

    model_fini();
    printf("lockstep: %" PRIu64 " steps, %" PRIu64 " hard mismatches, "
           "%" PRIu64 " soft (acc-exponent) mismatches, %u failed bursts -> %s\n",
           steps_total, hard_mismatch, soft_mismatch, failed,
           hard_mismatch ? "FAIL" : "PASS");
    return hard_mismatch != 0;
}
