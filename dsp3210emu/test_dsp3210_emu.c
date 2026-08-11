/*
 * test_dsp3210_emu.c — unit tests for the DSP3210 reference emulator.
 *
 * Programs are hand-encoded from the field layouts of IM chapter 10
 * (the same layouts the validated reference disassembler uses); one
 * vector (the ROM boot stub's `r5 = pc - 0x24`) is a raw ROM word.
 */

#include "dsp3210_emu.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

/* ---- register codes (IM Table 10-2) ---- */
static unsigned RC(int r)          /* r0-r22 */
{
    if (r == 0) return 0;
    if (r <= 14) return (unsigned)r;
    if (r <= 19) return (unsigned)r + 2;
    return (unsigned)r + 4;
}
#define RC_PC   15u
#define RC_MIN  22u   /* -n */
#define RC_PLUS 23u   /* +n */
#define RC_PCSH 30u

/* ---- encoders ---- */
static uint32_t e_cgoto(unsigned c, unsigned rb, int n)          /* 0b/1b */
{ return 0x80000000u | (c << 21) | (rb << 16) | ((uint32_t)n & 0xFFFFu); }
#define E_NOP     e_cgoto(0, 0, 0)
#define E_IRETURN e_cgoto(1, RC_PCSH, 0)

static uint32_t e_loop(unsigned rm, unsigned rb, int n)          /* 3a */
{ return (0x03u << 26) | (rm << 21) | (rb << 16) | ((uint32_t)n & 0xFFFFu); }

static uint32_t e_call(unsigned rm, unsigned rb, int n)          /* 4a */
{ return (0x04u << 26) | (rm << 21) | (rb << 16) | ((uint32_t)n & 0xFFFFu); }

static uint32_t e_add3(int lng, unsigned rd, unsigned rs3, int n)/* 5a/5b */
{ return ((lng ? 0x25u : 0x05u) << 26) | (rd << 21) | (rs3 << 16)
       | ((uint32_t)n & 0xFFFFu); }

static uint32_t e_alur(int lng, unsigned f, unsigned rd, unsigned rs1,
                       unsigned c, unsigned rs2)                 /* 6a/6b */
{ return ((uint32_t)lng << 31) | (0x0Cu << 25) | (f << 21) | (rd << 16)
       | (rs1 << 11) | (c << 5) | rs2; }

static uint32_t e_alui(int lng, unsigned f, unsigned rd, int n)  /* 6c/6d */
{ return ((uint32_t)lng << 31) | (0x0Du << 25) | (f << 21) | (rd << 16)
       | ((uint32_t)n & 0xFFFFu); }

static uint32_t e_mvdir(unsigned t, unsigned w, unsigned rh, unsigned L)
{ return (0x07u << 26) | (t << 24) | (w << 21) | (rh << 16) | L; } /* 7a */

static uint32_t e_mvind(unsigned t, unsigned w, unsigned rh, unsigned rp,
                        unsigned ri)                             /* 7c */
{ return (0x27u << 26) | (t << 24) | (w << 21) | (rh << 16) | (rp << 11)
       | ri; }

static uint32_t e_mvior(unsigned t, unsigned w, unsigned rh, unsigned ior)
{ return (0x27u << 26) | (t << 24) | (w << 21) | (rh << 16) | (1u << 10)
       | ior; }                                                  /* 7b */

static uint32_t e_do(unsigned k, unsigned l)                     /* 3b */
{ return (0x23u << 26) | (k << 11) | l; }

static uint32_t e_doreg(unsigned k, unsigned rm)                 /* 3c */
{ return (0x23u << 26) | (1u << 25) | (k << 11) | rm; }

static uint32_t e_shor(unsigned rd, unsigned rs, unsigned n)     /* 4b */
{ return (0x24u << 26) | (rd << 21) | (rs << 16) | (n & 0xFFFFu); }

static uint32_t e_goto24(unsigned rb, uint32_t m)                /* 8a */
{ return (5u << 29) | (((m >> 16) & 0xFFu) << 21) | (rb << 16)
       | (m & 0xFFFFu); }

static uint32_t e_set24(unsigned rd, uint32_t m)                 /* 8b */
{ return (6u << 29) | (((m >> 16) & 0xFFu) << 21) | (rd << 16)
       | (m & 0xFFFFu); }

static uint32_t e_call24(unsigned rm, uint32_t m)                /* 8c */
{ return (7u << 29) | (((m >> 16) & 0xFFu) << 21) | (rm << 16)
       | (m & 0xFFFFu); }

/* DA fields: X/Y/Z 7-bit p:i */
static unsigned DF(unsigned p, unsigned i) { return (p << 3) | i; }
#define DF_ACC(n)  DF(0, n)
#define DF_NOWR    0x07u

static uint32_t e_damac(unsigned fmt, unsigned m, unsigned fs, unsigned ss,
                        unsigned n, unsigned x, unsigned y, unsigned z)
{ return (fmt << 29) | (m << 26) | (fs << 24) | (ss << 23) | (n << 21)
       | (x << 14) | (y << 7) | z; }

static uint32_t e_daspec(unsigned g, unsigned n, unsigned y, unsigned z)
{ return (0x0Fu << 27) | (g << 23) | (n << 21) | (y << 7) | z; }

/* ALU F codes */
enum { F_ADD = 0, F_SHL = 1, F_RSUB = 2, F_CRADD = 3, F_SUB = 4,
       F_ANDC = 6, F_CMP = 7, F_XOR = 8, F_ROR = 9, F_OR = 10,
       F_ROL = 11, F_SHR = 12, F_ASR = 13, F_AND = 14, F_BTST = 15 };
/* condition codes */
enum { C_FALSE = 0, C_TRUE = 1, C_PL = 2, C_MI = 3, C_NE = 4, C_EQ = 5,
       C_CS = 9 };
/* W field */
enum { W_BYTE = 0, W_CHAR = 1, W_USHORT = 2, W_SHORT = 3, W_HBYTE = 4,
       W_LONG = 7 };

/* ---- harness ---- */
#define MEMSZ (1u << 20)
static uint8_t membuf[MEMSZ];
static dsp3210_emu S;

static void prog_at(uint32_t addr, const uint32_t *words, int n)
{
    int i;
    memset(membuf, 0, sizeof membuf);
    dsp3210_init(&S, membuf, MEMSZ);
    for (i = 0; i < n; i++)
        dsp3210_poke(&S, addr + 4u * (uint32_t)i, 4, words[i]);
    S.pc = addr;
    S.npc = addr + 4;
}

static void prog(const uint32_t *words, int n) { prog_at(0, words, n); }

static int run(int max)
{
    int st = DSP3210_STEP_OK, i;
    for (i = 0; i < max && st == DSP3210_STEP_OK; i++)
        st = dsp3210_step(&S);
    return st;
}

static void steps(int n) { while (n--) dsp3210_step(&S); }

/* ---- tests ---- */

static void test_set24_shiftor(void)
{
    const uint32_t p[] = {
        e_set24(RC(2), 0x123456),           /* r2 = (ushort24) 0x123456 */
        e_shor(RC(22), RC(0), 0x5003),      /* r22 = r0 <<| 0x5003 */
        e_shor(RC(3), RC(2), 0x5003),       /* r3 = r2 <<| 0x5003 */
    };
    prog(p, 3);
    steps(3);
    CHECK(S.r[2] == 0x123456);
    CHECK(S.r[22] == 0x50030000);
    CHECK(S.r[3] == 0x50133456);
    /* cross-check against the ROM boot stub encoding 93405003 */
    CHECK(e_shor(RC(22), RC(0), 0x5003) == 0x93405003u);
}

static void test_pc_reads_plus8(void)
{
    /* the ROM's own oracle: at address 0x1C, `r5 = pc - 0x24` (word
     * 0x94AFFFDC) must produce r5 = 0 [dsp3210dis README] */
    const uint32_t p[] = { 0x94AFFFDCu };
    prog_at(0x1C, p, 1);
    steps(1);
    CHECK(S.r[5] == 0);
    CHECK(e_add3(1, RC(5), RC_PC, -0x24) == 0x94AFFFDCu);
}

static void test_add_flags(void)
{
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 0x7FFF),        /* r1 = (short) 0x7fff */
        e_add3(0, RC(1), RC(1), 1),             /* r1 = (short) r1 + 1 */
    };
    prog(p, 2);
    steps(2);
    CHECK(S.r[1] == 0xFFFF8000u);               /* sign-extended */
    CHECK((S.ps & 0xF) == (DSP3210_PS_n | DSP3210_PS_v));

    /* 32-bit carry */
    const uint32_t q[] = {
        e_set24(RC(1), 0),
        e_alui(1, F_SUB, RC(1), 1),             /* r1 = r1 - 1 = -1 */
        e_alur(1, F_ADD, RC(2), RC(1), C_TRUE, RC(1)),  /* -1 + -1 */
    };
    prog(q, 3);
    steps(3);
    CHECK(S.r[2] == 0xFFFFFFFEu);
    CHECK((S.ps & DSP3210_PS_c) != 0);          /* carry out */
    CHECK((S.ps & DSP3210_PS_v) == 0);
}

static void test_sub_borrow_and_negate(void)
{
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 5),
        e_alui(1, F_CMP, RC(1), 7),             /* r1 - 7: borrow */
    };
    prog(p, 2);
    steps(2);
    CHECK((S.ps & DSP3210_PS_c) != 0);
    CHECK((S.ps & DSP3210_PS_n) != 0);
    CHECK(S.r[1] == 5);                         /* compare stores nothing */

    /* negate special cases (SUBTRACT page) */
    const uint32_t q[] = {
        e_alur(1, F_SUB, RC(2), RC(0), C_TRUE, RC(0)),  /* r2 = -r0 = 0 */
    };
    prog(q, 1);
    steps(1);
    CHECK(S.r[2] == 0);
    CHECK((S.ps & DSP3210_PS_c) == 0);          /* c = 0 only for rS = 0 */
}

static void test_delay_slot(void)
{
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 5),             /* 00: r1 = 5 */
        e_alui(1, F_CMP, RC(1), 5),             /* 04: r1 - 5 → eq */
        e_cgoto(C_EQ, RC(0), 0x20),             /* 08: if (eq) goto 0x20 */
        e_add3(0, RC(3), RC(0), 1),             /* 0c: delay slot: runs */
        e_add3(0, RC(4), RC(0), 2),             /* 10: skipped */
        E_NOP, E_NOP, E_NOP,                    /* 14/18/1c */
        e_add3(0, RC(5), RC(0), 3),             /* 20: target */
    };
    prog(p, 9);
    steps(5);
    CHECK(S.r[3] == 1);                         /* delay slot executed */
    CHECK(S.r[4] == 0);                         /* fall-through skipped */
    CHECK(S.r[5] == 3);                         /* target reached */
}

static void test_back_to_back_branches(void)
{
    /* I1: goto A / I2: goto B executes I1, I2, A, B [IM §4.4.2.3] */
    const uint32_t p[] = {
        e_cgoto(C_TRUE, RC(0), 0x20),           /* 00: goto 0x20 (A) */
        e_cgoto(C_TRUE, RC(0), 0x30),           /* 04: goto 0x30 (B) */
        0, 0, 0, 0, 0, 0,
        e_add3(0, RC(1), RC(0), 0xA),           /* 20: A: r1 = 0xa */
        0, 0, 0,
        e_add3(0, RC(2), RC(0), 0xB),           /* 30: B: r2 = 0xb */
    };
    prog(p, 13);
    steps(4);
    CHECK(S.r[1] == 0xA);
    CHECK(S.r[2] == 0xB);
    CHECK(S.pc == 0x34);
}

static void test_call_return(void)
{
    const uint32_t p[] = {
        e_call(RC(18), RC(0), 0x20),            /* 00: call 0x20 (r18) */
        e_add3(0, RC(1), RC(0), 1),             /* 04: delay slot */
        e_add3(0, RC(2), RC(0), 2),             /* 08: after return */
        0, 0, 0, 0, 0,
        e_add3(0, RC(3), RC(0), 3),             /* 20: sub body */
        e_cgoto(C_TRUE, RC(18), 0),             /* 24: return (r18) */
        E_NOP,                                  /* 28: delay slot */
    };
    prog(p, 11);
    steps(6);
    CHECK(S.r[18] == 0x08);                     /* insn + 8 */
    CHECK(S.r[1] == 1 && S.r[3] == 3 && S.r[2] == 2);
}

static void test_call24_goto24(void)
{
    const uint32_t p[] = {
        e_goto24(RC(0), 0x40),                  /* 00: goto 0x40 */
        E_NOP,
    };
    prog(p, 2);
    steps(2);
    CHECK(S.pc == 0x40);

    const uint32_t q[] = { e_call24(RC(17), 0x123400), E_NOP };
    prog(q, 2);
    steps(2);
    CHECK(S.r[17] == 8);
    CHECK(S.pc == 0x123400);
}

static void test_incr_decr_sp(void)
{
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 7),
        e_alur(1, F_ADD, RC(2), RC(1), C_TRUE, RC_PLUS),  /* r2 = r1 + 1 */
        e_alur(1, F_ADD, RC(3), RC(1), C_TRUE, RC_MIN),   /* r3 = r1 - 1 */
        e_add3(0, RC(21), RC(0), 100),                    /* sp = 100 */
        e_alur(1, F_ADD, RC(21), RC(21), C_TRUE, RC_PLUS),/* sp = sp++ */
        e_alur(1, F_ADD, RC(21), RC(21), C_TRUE, RC_MIN), /* sp = sp-- */
        e_alur(1, F_ADD, RC(21), RC(21), C_TRUE, RC_MIN), /* sp = sp-- */
    };
    prog(p, 7);
    steps(7);
    CHECK(S.r[2] == 8);
    CHECK(S.r[3] == 6);
    CHECK(S.r[21] == 96);                       /* 100 + 4 - 4 - 4 */
}

static void test_conditional_alu(void)
{
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 1),             /* flags: n=0 z=0 */
        e_alur(1, F_ADD, RC(2), RC(1), C_MI, RC(1)),   /* not taken */
        e_alur(1, F_ADD, RC(3), RC(1), C_PL, RC(1)),   /* taken */
    };
    prog(p, 3);
    steps(3);
    CHECK(S.r[2] == 0);
    CHECK(S.r[3] == 2);
}

static void test_goto_loop(void)
{
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 3),             /* 00: counter = 3 */
        e_add3(0, RC(2), RC(0), 0),             /* 04: r2 = 0 */
        e_add3(1, RC(2), RC(2), 1),             /* 08: L: r2++ */
        e_loop(RC(1), RC(0), 0x08),             /* 0c: if(r1-->=0) goto L */
        E_NOP,                                  /* 10: delay slot */
        e_add3(0, RC(3), RC(0), 9),             /* 14: after */
    };
    prog(p, 6);
    run(40);
    /* body runs once + 4 taken branches (counter 3,2,1,0) = 5 times */
    CHECK(S.r[2] == 5);
    CHECK(S.r[1] == (uint32_t)-2);
    CHECK(S.r[3] == 9);
}

static void test_do_loops(void)
{
    const uint32_t p[] = {
        e_do(1, 3),                             /* next 2 insns, 4 times */
        e_add3(1, RC(2), RC(2), 1),
        e_add3(1, RC(3), RC(3), 2),
        e_add3(0, RC(4), RC(0), 7),             /* after loop */
    };
    prog(p, 4);
    steps(1 + 8 + 1);
    CHECK(S.r[2] == 4);
    CHECK(S.r[3] == 8);
    CHECK(S.r[4] == 7);

    const uint32_t q[] = {
        e_add3(0, RC(5), RC(0), 9),             /* count-1 in r5 */
        e_doreg(0, RC(5)),                      /* 1 insn, 10 times */
        e_add3(1, RC(2), RC(2), 1),
        e_add3(0, RC(4), RC(0), 1),
    };
    prog(q, 4);
    steps(2 + 10 + 1);
    CHECK(S.r[2] == 10);
    CHECK(S.r[4] == 1);
}

static void test_moves_and_endianness(void)
{
    const uint32_t p[] = {
        e_set24(RC(1), 0x100),
        e_set24(RC(2), 0x11223344),             /* only 24 bits: 0x223344 */
        e_shor(RC(2), RC(2), 0x1122),           /* r2 = 0x11223344 */
        e_mvind(1, W_LONG, RC(2), RC(1), RC_PLUS),   /* *r1++ = r2 */
        e_set24(RC(1), 0x100),
        e_mvind(0, W_BYTE, RC(3), RC(1), RC_PLUS),   /* r3 = (byte) *r1++ */
        e_mvind(0, W_CHAR, RC(4), RC(1), 0),         /* r4 = (char) *r1 */
        e_set24(RC(1), 0x100),
        e_mvind(0, W_USHORT, RC(5), RC(1), RC_PLUS), /* r5 = (ushort)*r1++ */
        e_mvind(0, W_SHORT, RC(6), RC(1), 0),        /* r6 = (short) *r1 */
        e_mvind(0, W_HBYTE, RC(7), RC(1), 0),        /* r7 = (hbyte) *r1 */
    };
    prog(p, 11);
    steps(11);
    CHECK(S.r[2] == 0x11223344);
    uint32_t v;
    dsp3210_peek(&S, 0x100, 4, &v);
    CHECK(v == 0x11223344);                     /* big-endian in memory */
    CHECK(S.r[3] == 0x11);                      /* first byte is the MSB */
    CHECK(S.r[4] == 0x22);
    CHECK(S.r[5] == 0x1122);
    CHECK(S.r[6] == 0x3344);
    CHECK(S.r[7] == 0x3300);                    /* hbyte: bits 15-8 */

    /* hbyte store */
    const uint32_t q[] = {
        e_set24(RC(2), 0xABCD),
        e_set24(RC(1), 0x200),
        e_mvind(1, W_HBYTE, RC(2), RC(1), RC_PLUS),  /* *r1++ = (hbyte) r2 */
    };
    prog(q, 3);
    steps(3);
    dsp3210_peek(&S, 0x200, 1, &v);
    CHECK(v == 0xAB);
    CHECK(S.r[1] == 0x201);                     /* byte-sized post-inc */
}

static void test_direct_moves_window(void)
{
    /* processor mode: *L targets $5003xxxx [IM §3.5.6] */
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 0x1234),
        e_mvdir(1, W_LONG, RC(1), 0xE000),      /* *0xe000 = r1 */
        e_mvdir(0, W_LONG, RC(2), 0xE000),      /* r2 = *0xe000 */
    };
    prog(p, 3);
    steps(3);
    CHECK(S.r[2] == 0x1234);
    uint32_t v;
    CHECK(dsp3210_peek(&S, 0x5003E000u, 4, &v) == 0);
    CHECK(v == 0x1234);
    uint32_t low;
    dsp3210_peek(&S, 0xE000, 4, &low);
    CHECK(low == 0);                            /* not written at $0000E000 */
}

static void test_io_registers(void)
{
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 0x0F),
        e_mvior(1, W_SHORT, RC(1), 0),          /* ps = (short) r1 */
        e_mvior(0, W_SHORT, RC(2), 0),          /* r2 = (short) ps */
        e_set24(RC(3), 0x3B80),
        e_mvior(1, W_SHORT, RC(3), 12),         /* pcw = (short) r3 (locks) */
        e_add3(0, RC(4), RC(0), 0x38F | 0x400), /* attempt rewrite */
        e_mvior(1, W_SHORT, RC(4), 12),         /* ignored: locked */
        e_mvior(0, W_SHORT, RC(5), 12),         /* r5 = pcw */
    };
    prog(p, 8);
    steps(2);
    CHECK((S.ps & 0xF) == 0xF);                 /* only CAU flags written */
    steps(6);         /* NB: the r2 = ps load itself then rewrites the
                         flags from the loaded value (loads set flags) */
    CHECK((S.r[2] & 0xF) == 0xF);
    CHECK(S.r[5] == 0x3B80);                    /* lock held */
    CHECK(S.pcw_locked);
}

static void test_waiti_bkpt(void)
{
    const uint32_t p[] = { 0x9DE0040Au /* waiti */, E_NOP };
    prog(p, 2);
    CHECK(run(10) == DSP3210_STEP_WAITI);

    const uint32_t q[] = { 0x9D60040Au /* bkpt */ };
    prog(q, 1);
    CHECK(run(10) == DSP3210_STEP_BKPT);

    /* the three spc encodings, byte-for-byte [DOC §1.5.4] */
    CHECK(e_mvior(1, W_LONG, RC(0), 10) == 0x9DE0040Au);
    CHECK(e_mvior(1, W_SHORT, RC(0), 10) == 0x9D60040Au);
    CHECK(e_mvior(1, W_BYTE, RC(0), 10) == 0x9D00040Au);
}

static void test_illegal_opcode_error(void)
{
    const uint32_t p[] = {
        e_set24(RC(22), 0x400),                 /* evtp = 0x400 */
        0x00000000u,                            /* 04: illegal opcode */
        e_add3(0, RC(9), RC(0), 1),             /* 08: never reached */
    };
    prog(p, 3);
    /* handler at evtp + 2*8 = 0x410 */
    dsp3210_poke(&S, 0x410, 4, e_add3(0, RC(7), RC(0), 0xEE));
    dsp3210_poke(&S, 0x414, 4, 0x9D00040Au);    /* sftrst */
    steps(4);
    CHECK(S.r[7] == 0xEE);
    CHECK(S.r[20] == 0x04 + 8);                 /* error trace register */
    CHECK(S.r[9] == 0);
    CHECK(S.level == DSP3210_LVL_BASE);         /* sftrst dropped level */
}

static void test_interrupt_ireturn(void)
{
    const uint32_t p[] = {
        e_set24(RC(22), 0x400),                 /* 00: evtp */
        e_set24(RC(1), 0x100),                  /* 04: emr = EXT0 */
        e_mvior(1, W_SHORT, RC(1), 8),          /* 08: */
        e_add3(1, RC(2), RC(2), 1),             /* 0c: main loop body */
        e_add3(1, RC(2), RC(2), 1),             /* 10: */
        e_add3(1, RC(2), RC(2), 1),             /* 14: */
        e_add3(0, RC(3), RC(0), 5),             /* 18: */
    };
    prog(p, 7);
    /* quick interrupt at evtp + 8*8 = 0x440: r7 = 1 ; ireturn */
    dsp3210_poke(&S, 0x440, 4, e_add3(0, RC(7), RC(0), 1));
    dsp3210_poke(&S, 0x444, 4, E_IRETURN);
    steps(4);                                   /* through 0x0c */
    dsp3210_acc_set(&S, 0, 42.0);
    dsp3210_request_interrupt(&S, DSP3210_VEC_EXT0);
    dsp3210_step(&S);                           /* dispatch: handler insn */
    CHECK(S.level == DSP3210_LVL_INTERRUPT);
    CHECK(S.pcsh == 0x14);                      /* resume + 4: the insn at
                                                   0x10 is held in irsh */
    CHECK(S.irsh_addr == 0x10);
    dsp3210_acc_set(&S, 0, -1.0);                              /* ISR clobbers a0... */
    steps(1);                                   /* handler body */
    steps(1);                                   /* ireturn */
    CHECK(S.r[7] == 1);
    CHECK(S.level == DSP3210_LVL_BASE);
    CHECK(dsp3210_acc_get(&S, 0) == 42.0);                      /* ...shadow restored it */
    steps(3);                                   /* 10, 14, 18 */
    CHECK(S.r[2] == 3);                         /* main flow intact */
    CHECK(S.r[3] == 5);
}

static void test_waiti_wakeup(void)
{
    const uint32_t p[] = {
        e_set24(RC(22), 0x400),
        e_set24(RC(1), 0x100),
        e_mvior(1, W_SHORT, RC(1), 8),          /* emr = EXT0 */
        0x9DE0040Au,                            /* 0c: waiti */
        e_add3(0, RC(4), RC(0), 7),             /* 10: latent instruction */
        e_add3(0, RC(5), RC(0), 8),             /* 14: after interrupt */
    };
    prog(p, 6);
    dsp3210_poke(&S, 0x440, 4, e_add3(0, RC(7), RC(0), 1));
    dsp3210_poke(&S, 0x444, 4, E_IRETURN);
    steps(4);                                   /* into waiti */
    CHECK(dsp3210_step(&S) == DSP3210_STEP_WAITI);
    dsp3210_request_interrupt(&S, DSP3210_VEC_EXT0);
    steps(1);                                   /* latent insn runs first */
    CHECK(S.r[4] == 7);
    CHECK(S.r[7] == 0);
    steps(2);                                   /* handler + ireturn */
    CHECK(S.r[7] == 1);
    steps(1);
    CHECK(S.r[5] == 8);                         /* resumed after latent */
}

static void test_address_error(void)
{
    const uint32_t p[] = {
        e_set24(RC(22), 0x400),
        e_set24(RC(1), 0x101),                  /* misaligned */
        e_mvind(0, W_LONG, RC(2), RC(1), 0),    /* r2 = *r1 → AERR */
        e_add3(0, RC(3), RC(0), 1),             /* reached only if masked */
    };
    prog(p, 4);
    dsp3210_poke(&S, 0x100, 4, 0xCAFEBABEu);
    steps(4);                                   /* emr[4] = 0: masked */
    CHECK(S.r[3] == 1);
    CHECK(S.level == DSP3210_LVL_BASE);
    CHECK(S.last_vector == DSP3210_VEC_AERR);
    /* the masked misaligned access completes with the low address bits
     * ignored (the AV ROM kernel's tcon write depends on this) */
    CHECK(S.r[2] == 0xCAFEBABEu);

    prog(p, 4);
    S.emr = 1u << 4;                            /* enable AERR */
    dsp3210_poke(&S, 0x420, 4, e_add3(0, RC(7), RC(0), 0xAE));
    steps(4);
    CHECK(S.r[7] == 0xAE);
    CHECK(S.level == DSP3210_LVL_ERROR);
}

static void test_cradd_rotates(void)
{
    const uint32_t p[] = {
        e_add3(0, RC(1), RC(0), 11),            /* 0b1011 */
        e_alur(1, F_CRADD, RC(2), RC(1), C_TRUE, RC(1)), /* >>1, LSB→c */
        e_alur(1, F_ROR, RC(3), RC(1), C_TRUE, RC(1)),   /* through carry */
    };
    prog(p, 3);
    steps(2);
    CHECK(S.r[2] == 5);
    CHECK((S.ps & DSP3210_PS_c) != 0);
    steps(1);                                   /* ror: 11>>1 | c<<31 */
    CHECK(S.r[3] == (5u | 0x80000000u));
    CHECK((S.ps & DSP3210_PS_c) != 0);          /* bit 0 of 11 */
}

static void test_shifts(void)
{
    const uint32_t p[] = {
        e_set24(RC(1), 0x8001),
        e_alui(1, F_SHL, RC(1), 16),            /* 0x80010000 */
        e_alui(1, F_ASR, RC(1), 16),            /* arithmetic → sign ext */
        e_alui(0, F_SHR, RC(1), 1),             /* (short) logical */
    };
    prog(p, 4);
    steps(2);
    CHECK(S.r[1] == 0x80010000u);
    steps(1);
    CHECK(S.r[1] == 0xFFFF8001u);
    steps(1);
    CHECK(S.r[1] == 0x4000u);                   /* short shr zero-extends */
}

static void test_da_fadd_store(void)
{
    /* *r3++ = a0 = *r1 + *r2   (fmt 1, M=101 → 1.0 * X) */
    const uint32_t p[] = {
        e_set24(RC(1), 0x100),
        e_set24(RC(2), 0x104),
        e_set24(RC(3), 0x108),
        e_damac(1, 5, 0, 0, 0, DF(2, 0), DF(1, 0), DF(3, 7)),
    };
    prog(p, 4);
    dsp3210_poke(&S, 0x100, 4, dsp3210_double_to_dsp32(3.25));
    dsp3210_poke(&S, 0x104, 4, dsp3210_double_to_dsp32(1.5));
    steps(4);
    CHECK(fabs(dsp3210_acc_get(&S, 0) - 4.75) < 1e-6);
    uint32_t v;
    dsp3210_peek(&S, 0x108, 4, &v);
    CHECK(fabs(dsp3210_dsp32_to_double(v) - 4.75) < 1e-6);
    CHECK(S.r[3] == 0x10C);                     /* Z post-increment */
    CHECK((S.ps & DSP3210_PS_N) == 0);
    CHECK((S.ps & DSP3210_PS_Z) == 0);
    CHECK((S.ctr & 1) == 0);
}

static void test_da_mult_acc(void)
{
    /* a1 = a0 + *r1++ * *r2   (fmt 3, M = a0) */
    const uint32_t p[] = {
        e_set24(RC(1), 0x100),
        e_set24(RC(2), 0x104),
        e_damac(3, 0, 0, 0, 1, DF(2, 0), DF(1, 7), DF_NOWR),
        /* a2 = -a1  (fmt 1, M=100 → 0.0 product, F sign on Y=a1) */
        e_damac(1, 4, 1, 0, 2, DF_ACC(0), DF_ACC(1), DF_NOWR),
    };
    prog(p, 4);
    dsp3210_poke(&S, 0x100, 4, dsp3210_double_to_dsp32(2.0));
    dsp3210_poke(&S, 0x104, 4, dsp3210_double_to_dsp32(-8.0));
    dsp3210_acc_set(&S, 0, 100.0);
    steps(3);
    CHECK(fabs(dsp3210_acc_get(&S, 1) - 84.0) < 1e-5);          /* 100 + 2*-8 */
    CHECK(S.r[1] == 0x104);
    steps(1);
    CHECK(fabs(dsp3210_acc_get(&S, 2) + 84.0) < 1e-5);
    CHECK((S.ps & DSP3210_PS_N) != 0);
    CHECK((S.ctr & 1) == 1);
}

static void test_da_tap(void)
{
    /* a0 = a3 + (*r4++ = *r1++) * *r2  (fmt 2 FMULT-ACC-TAP) */
    const uint32_t p[] = {
        e_set24(RC(1), 0x100),
        e_set24(RC(2), 0x104),
        e_set24(RC(4), 0x110),
        e_damac(2, 3, 0, 0, 0, DF(2, 0), DF(1, 7), DF(4, 7)),
    };
    prog(p, 4);
    dsp3210_poke(&S, 0x100, 4, dsp3210_double_to_dsp32(1.25));
    dsp3210_poke(&S, 0x104, 4, dsp3210_double_to_dsp32(4.0));
    dsp3210_acc_set(&S, 3, 10.0);
    steps(4);
    CHECK(fabs(dsp3210_acc_get(&S, 0) - 15.0) < 1e-5);
    uint32_t v;
    dsp3210_peek(&S, 0x110, 4, &v);
    CHECK(v == dsp3210_double_to_dsp32(1.25));  /* tap passes Y through */
    CHECK(S.r[4] == 0x114);
}

static void test_da_int_float(void)
{
    /* a0 = float16(*r1++) ; *r2 = a1 = int16(a0) */
    const uint32_t p[] = {
        e_set24(RC(1), 0x100),
        e_set24(RC(2), 0x104),
        e_daspec(2, 0, DF(1, 7), DF_NOWR),      /* float16 */
        e_daspec(3, 1, DF_ACC(0), DF(2, 0)),    /* int16 */
    };
    prog(p, 4);
    dsp3210_poke(&S, 0x100, 2, 0xFFFB);         /* -5 as int16 */
    steps(4);
    CHECK(dsp3210_acc_get(&S, 0) == -5.0);
    CHECK(S.r[1] == 0x102);                     /* float16 Y post-inc = 2 */
    uint32_t v;
    dsp3210_peek(&S, 0x104, 2, &v);
    CHECK(v == 0xFFFB);                         /* halfword Z write */

    /* int32 saturation + rounding modes.  int32 deposits a raw
     * integer in the accumulator's LANE, so the defined
     * way to observe it is the float32 round trip. */
    const uint32_t q[] = {
        e_daspec(9, 0, DF_ACC(1), DF_NOWR),     /* a0 = int32(a1) */
        e_daspec(8, 2, DF_ACC(0), DF_NOWR),     /* a2 = float32(a0) */
    };
    prog(q, 2);
    dsp3210_acc_set(&S, 1, 1e30);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 2) == 2147483647.0);              /* saturated */

    prog(q, 2);
    dsp3210_acc_set(&S, 1, -2.5);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 2) == -2.0);                      /* nearest, ties up */
    prog(q, 2);
    S.dauc = 1u << 4;                           /* truncate to -inf */
    dsp3210_acc_set(&S, 1, -2.5);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 2) == -3.0);
    prog(q, 2);
    S.dauc = 3u << 4;                           /* truncate to 0 */
    dsp3210_acc_set(&S, 1, -2.5);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 2) == -2.0);
}

static void test_da_int_lane(void)
{
    /* [IM INT32/INT16/OC pages] the integer conversions
     * deposit a RAW INTEGER in the accumulator's mantissa+guard lane
     * (int32: bits 39-8; int16: the upper 16; oc: the MSB) — only the
     * exponent is unpredictable — and ic/float16/float32 read the same
     * lanes.  Shipped code splits a phase accumulator with exactly
     * this round trip:
     *   *r8 = a0 = int32(a3) ; a0 = float32(a0) ; a0 = -a0 + a3
     */
    const uint32_t p[] = {
        e_set24(RC(8), 0x100),
        e_daspec(9, 0, DF_ACC(3), DF(8, 0)),    /* *r8 = a0 = int32(a3) */
        e_daspec(8, 0, DF_ACC(0), DF_NOWR),     /* a0 = float32(a0) */
        e_damac(1, 4, 1, 0, 0, 0, DF_ACC(0), DF_NOWR), /* a0 = -a0 (tmp) */
        e_damac(1, 5, 0, 0, 0, DF_ACC(3), DF_ACC(0), DF_NOWR),
                                                /* a0 = a0 + a3 = frac */
    };
    prog(p, 5);
    S.dauc = 3u << 4;                           /* truncate toward 0 */
    dsp3210_acc_set(&S, 3, 56.75);
    steps(5);
    uint32_t v;
    dsp3210_peek(&S, 0x100, 4, &v);
    CHECK(v == 56);                             /* Z write: the integer */
    CHECK(fabs(dsp3210_acc_get(&S, 0) - 0.75) < 1e-6);  /* frac part */

    /* int16 -> float16 round trip through the lane's upper 16 bits */
    const uint32_t q[] = {
        e_daspec(3, 1, DF_ACC(3), DF_NOWR),     /* a1 = int16(a3) */
        e_daspec(2, 2, DF_ACC(1), DF_NOWR),     /* a2 = float16(a1) */
    };
    prog(q, 2);
    dsp3210_acc_set(&S, 3, -123.4);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 2) == -123.0);

    /* oc -> ic round trip through the lane's top byte (unsigned) */
    const uint32_t r[] = {
        e_daspec(1, 1, DF_ACC(3), DF_NOWR),     /* a1 = oc(a3) */
        e_daspec(0, 2, DF_ACC(1), DF_NOWR),     /* a2 = ic(a1) */
    };
    prog(r, 2);
    S.dauc = 0x0F;                              /* unsigned linear both */
    dsp3210_acc_set(&S, 3, 200.0);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 2) == 200.0);
}

static void test_da_ieee_dsp(void)
{
    /* a0 = dsp(*r1) ; *r2 = a1 = ieee(a0) */
    const uint32_t p[] = {
        e_set24(RC(1), 0x100),
        e_set24(RC(2), 0x104),
        e_daspec(13, 0, DF(1, 0), DF_NOWR),     /* dsp */
        e_daspec(12, 1, DF_ACC(0), DF(2, 0)),   /* ieee */
    };
    prog(p, 4);
    float f = 12.375f;
    uint32_t fb;
    memcpy(&fb, &f, 4);
    dsp3210_poke(&S, 0x100, 4, fb);
    steps(4);
    CHECK(dsp3210_acc_get(&S, 0) == 12.375);
    uint32_t v;
    dsp3210_peek(&S, 0x104, 4, &v);
    CHECK(v == fb);                             /* round trip */

    /* IEEE +inf saturates, NaN raises vector 6 when enabled */
    prog(p, 4);
    dsp3210_poke(&S, 0x100, 4, 0x7F800000u);    /* +inf */
    steps(3);
    CHECK(dsp3210_double_to_dsp32(dsp3210_acc_get(&S, 0)) == 0x7FFFFFFFu);
    CHECK((S.ps & DSP3210_PS_V) != 0);

    prog(p, 3);
    dsp3210_poke(&S, 0x100, 4, 0x7FC00000u);    /* NaN */
    steps(3);
    CHECK(S.last_vector == DSP3210_VEC_NAN);    /* raised (masked) */
}

static void test_da_seed(void)
{
    const uint32_t p[] = { e_daspec(14, 0, DF_ACC(1), DF_NOWR) };
    double xs[] = { 2.0, 0.75, 1000.0, -3.5 };
    int i;
    for (i = 0; i < 4; i++) {
        prog(p, 1);
        dsp3210_acc_set(&S, 1, xs[i]);
        steps(1);
        CHECK(fabs(dsp3210_acc_get(&S, 0) * xs[i] - 1.0) < 0.30);   /* ~3-bit seed */
        CHECK((dsp3210_acc_get(&S, 0) < 0) == (xs[i] < 0));
    }
}

static void test_da_ic_oc(void)
{
    /* unsigned linear byte in/out (dauc CONV = 1111) */
    const uint32_t p[] = {
        e_daspec(0, 0, DF(1, 7), DF_NOWR),      /* a0 = ic(*r1++) */
        e_daspec(1, 1, DF_ACC(0), DF(2, 0)),    /* *r2 = a1 = oc(a0) */
    };
    prog(p, 2);
    S.dauc = 0x0F;
    S.r[1] = 0x100;
    S.r[2] = 0x104;
    dsp3210_poke(&S, 0x100, 1, 200);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 0) == 200.0);
    CHECK(S.r[1] == 0x101);                     /* ic post-inc is ±1 */
    uint32_t v;
    dsp3210_peek(&S, 0x104, 1, &v);
    CHECK(v == 200);

    /* µ-law: code with all-complemented zero decodes to 0; roundtrip a
     * mid-scale value through decode(encode()) */
    prog(p, 2);
    S.dauc = 0;                                 /* µ-law in and out */
    S.r[1] = 0x100;
    S.r[2] = 0x104;
    dsp3210_poke(&S, 0x100, 1, 0xFF);           /* ~0xFF = 0: M=0,N=0,+ */
    steps(2);
    CHECK(dsp3210_acc_get(&S, 0) == 0.0);

    prog(p, 2);
    S.dauc = 0;
    S.r[1] = 0x100;
    S.r[2] = 0x104;
    dsp3210_poke(&S, 0x100, 1, 0x9A);
    steps(2);
    dsp3210_peek(&S, 0x104, 1, &v);
    CHECK(v == 0x9A);                           /* encode(decode(b)) == b */
}

static void test_da_ifalt(void)
{
    const uint32_t p[] = {
        /* a0 = a1 - a2 → sets N */
        e_damac(1, 5, 0, 1, 0, DF_ACC(2), DF_ACC(1), DF_NOWR),
        e_daspec(5, 3, DF_ACC(1), DF_NOWR),     /* a3 = ifalt(a1) */
    };
    prog(p, 2);
    dsp3210_acc_set(&S, 1, 1.0); dsp3210_acc_set(&S, 2, 5.0); dsp3210_acc_set(&S, 3, 99.0);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 0) == -4.0);
    CHECK(dsp3210_acc_get(&S, 3) == 1.0);                       /* N was set → loaded */

    prog(p, 2);
    dsp3210_acc_set(&S, 1, 9.0); dsp3210_acc_set(&S, 2, 5.0); dsp3210_acc_set(&S, 3, 99.0);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 3) == 99.0);                      /* N clear → kept */
}

static void test_dsp32_format(void)
{
    /* spot values from the format definition [DOC §1.5.6] */
    CHECK(dsp3210_dsp32_to_double(0) == 0.0);
    CHECK(dsp3210_dsp32_to_double(0x00000080u) == 1.0);   /* 1.0×2^0 */
    CHECK(dsp3210_dsp32_to_double(0x00000081u) == 2.0);
    CHECK(dsp3210_dsp32_to_double(0x80000081u) == -4.0);  /* -2×2^1 */
    CHECK(dsp3210_double_to_dsp32(1.0) == 0x00000080u);
    CHECK(dsp3210_double_to_dsp32(-4.0) == 0x80000081u);
    CHECK(dsp3210_double_to_dsp32(0.0) == 0);
    /* dirty zero: e = 0 with junk mantissa is still zero */
    CHECK(dsp3210_dsp32_to_double(0x12345600u) == 0.0);
    /* -1.0 = -2 × 2^-1 */
    CHECK(dsp3210_dsp32_to_double(dsp3210_double_to_dsp32(-1.0)) == -1.0);
    /* round-trip a pile of values */
    double vals[] = { 3.14159, -0.001, 1e20, -1e-20, 65536.0, -65535.5 };
    int i;
    for (i = 0; i < 6; i++) {
        double r = dsp3210_dsp32_to_double(dsp3210_double_to_dsp32(vals[i]));
        CHECK(fabs(r - vals[i]) <= fabs(vals[i]) * 0x1p-22);
    }
}


/* ---- hardware-verified corrections found against shipped code ---- */

static void test_da_store_thru_y(void)
{
    /* Z with p=1111 stores through the Y operand's own effective
     * address; Z's I bits post-modify Y's pointer.  The shipped
     * in-place int->float convert: *r1 = a0 = float32(*r1). */
    {
        const uint32_t p[] = {
            e_set24(RC(1), 0x100),
            e_daspec(8 /* float32 */, 0, DF(1, 0), DF(15, 0)),
        };
        prog(p, 2);
        dsp3210_poke(&S, 0x100, 4, 240);        /* a raw integer */
        steps(2);
        CHECK(fabs(dsp3210_acc_get(&S, 0) - 240.0) < 1e-9);
        uint32_t v;
        dsp3210_peek(&S, 0x100, 4, &v);
        CHECK(v == dsp3210_double_to_dsp32(240.0));   /* written back */
        CHECK(S.r[1] == 0x100);                 /* Z i=000: no advance */
    }
    /* MAC form with post-increment: *r2++ = a2 = *r2 + a0 (0x3440087F) */
    {
        const uint32_t p[] = {
            e_set24(RC(2), 0x200),
            e_damac(1, 5, 0, 0, 2, DF_ACC(0), DF(2, 0), DF(15, 7)),
        };
        prog(p, 2);
        dsp3210_poke(&S, 0x200, 4, dsp3210_double_to_dsp32(2.5));
        dsp3210_acc_set(&S, 0, 10.0);
        steps(2);
        CHECK(fabs(dsp3210_acc_get(&S, 2) - 12.5) < 1e-6);
        uint32_t v;
        dsp3210_peek(&S, 0x200, 4, &v);
        CHECK(v == dsp3210_double_to_dsp32(12.5));    /* in-place RMW */
        CHECK(S.r[2] == 0x204);                 /* Z i=111 advances Y's rP */
    }
    /* accumulator Y: p=1111 stores nothing, modifies nothing */
    {
        const uint32_t p[] = {
            e_set24(RC(2), 0x200),
            e_damac(3, 4, 0, 0, 0, DF_ACC(1), DF_ACC(1), 0x7F),
        };
        prog(p, 2);
        dsp3210_poke(&S, 0x200, 4, 0x11223344u);
        dsp3210_acc_set(&S, 1, 3.0);
        steps(2);
        CHECK(fabs(dsp3210_acc_get(&S, 0) - 9.0) < 1e-6);
        uint32_t v;
        dsp3210_peek(&S, 0x200, 4, &v);
        CHECK(v == 0x11223344u);                /* untouched */
        CHECK(S.r[2] == 0x200);
    }
}

static void test_da_mult_latency(void)
{
    /* [IM §4.4.2.2] Latency 2, the manual's own example:
     *   I1  a0 = a0 + *r1 * *r2
     *   I2  a0 = a0 + a1
     *   I3  nop
     *   I4  a2 = a0 * a0      <- multiplier: uses the a0 from I1 (7)
     *   I5  a1 = a2 + a0      <- adder a2 is live (I4); X=a0 from I2 */
    const uint32_t p[] = {
        e_set24(RC(1), 0x100),
        e_set24(RC(2), 0x104),
        e_damac(3, 0, 0, 0, 0, DF(2, 0), DF(1, 0), DF_NOWR),   /* I1 */
        e_damac(1, 5, 0, 0, 0, DF_ACC(1), DF_ACC(0), DF_NOWR), /* I2 */
        E_NOP,                                                 /* I3 */
        e_damac(3, 4, 0, 0, 2, DF_ACC(0), DF_ACC(0), DF_NOWR), /* I4 */
        e_damac(1, 5, 0, 0, 1, DF_ACC(0), DF_ACC(2), DF_NOWR), /* I5 */
    };
    prog(p, 7);
    dsp3210_poke(&S, 0x100, 4, dsp3210_double_to_dsp32(2.0));
    dsp3210_poke(&S, 0x104, 4, dsp3210_double_to_dsp32(3.0));
    dsp3210_acc_set(&S, 0, 1.0);
    dsp3210_acc_set(&S, 1, 10.0);
    steps(7);
    /* I1: a0 = 1 + 6 = 7; I2: a0 = 7 + 10 = 17;
     * I4: a2 = 7 * 7 = 49 (NOT 17*17 = 289);
     * I5: a1 = 49 + 17 = 66 (adder lane live, X three back) */
    CHECK(fabs(dsp3210_acc_get(&S, 2) - 49.0) < 1e-6);
    CHECK(fabs(dsp3210_acc_get(&S, 1) - 66.0) < 1e-6);
    CHECK(fabs(dsp3210_acc_get(&S, 0) - 17.0) < 1e-6);
}

static void test_da_write_latency(void)
{
    /* [IM §4.4.2.1] Latency 1, the manual's own example:
     *   I1  *r3 = a0 = a0
     *   I2  *r3 = a3 = a3
     *   I3, I4  nop
     *   I5  a1 = *r3          <- reads the value written in I1, not I2 */
    const uint32_t p[] = {
        e_set24(RC(3), 0x100),
        e_damac(1, 4, 0, 0, 0, 0, DF_ACC(0), DF(3, 0)),        /* I1 */
        e_damac(1, 4, 0, 0, 3, 0, DF_ACC(3), DF(3, 0)),        /* I2 */
        E_NOP, E_NOP,                                          /* I3 I4 */
        e_damac(1, 4, 0, 0, 1, 0, DF(3, 0), DF_NOWR),          /* I5 */
        e_mvind(0, W_LONG, RC(7), RC(3), 0),   /* I6: CA read, window over */
    };
    prog(p, 7);
    dsp3210_poke(&S, 0x100, 4, dsp3210_double_to_dsp32(9.0));
    dsp3210_acc_set(&S, 0, 1.5);
    dsp3210_acc_set(&S, 3, 2.5);
    steps(6);
    CHECK(fabs(dsp3210_acc_get(&S, 1) - 1.5) < 1e-6);   /* I1's value */
    uint32_t v;
    dsp3210_peek(&S, 0x100, 4, &v);                     /* host: committed */
    CHECK(v == dsp3210_double_to_dsp32(2.5));
    steps(1);                                           /* I6: shadow gone */
    CHECK(S.r[7] == dsp3210_double_to_dsp32(2.5));
}

static void test_da_cond_latency(void)
{
    /* [IM §4.4.2.4] Latency 4: a DAU condition tested by a branch or
     * conditional ALU op is the one established four instructions
     * back; ifalt/ifaeq/ifagt stay zero-latency. */
    enum { C_AGT = 24, C_ALT = 19 };
    const uint32_t p[] = {
        e_damac(1, 4, 0, 0, 0, 0, DF_ACC(1), DF_NOWR),  /* I1: a0=a1 (+) */
        e_damac(1, 4, 0, 0, 0, 0, DF_ACC(2), DF_NOWR),  /* I2: a0=a2 (-) */
        E_NOP, E_NOP,                                   /* I3 I4 */
        e_alur(1, F_ADD, RC(7), RC(0), C_AGT, RC_PLUS), /* I5: if(agt) r7=1 */
        e_alur(1, F_ADD, RC(8), RC(0), C_ALT, RC_PLUS), /* I6: if(alt) r8=1 */
    };
    prog(p, 6);
    dsp3210_acc_set(&S, 1, 5.0);                        /* agt after I1 */
    dsp3210_acc_set(&S, 2, -3.0);                       /* alt after I2 */
    steps(6);
    /* I5 tests the flags established at I1 (agt) -> taken.
     * I6 tests the flags established at I2 (alt) -> taken. */
    CHECK(S.r[7] == 1);
    CHECK(S.r[8] == 1);

    /* ifalt reads the LIVE flags: immediately after a negative result */
    const uint32_t q[] = {
        e_damac(1, 4, 0, 0, 0, 0, DF_ACC(2), DF_NOWR),  /* a0 = a2 (< 0) */
        e_daspec(5 /* ifalt */, 3, DF_ACC(1), DF_NOWR), /* a3 = ifalt(a1) */
    };
    prog(q, 2);
    dsp3210_acc_set(&S, 1, 7.0);
    dsp3210_acc_set(&S, 2, -3.0);
    dsp3210_acc_set(&S, 3, 0.0);
    steps(2);
    CHECK(fabs(dsp3210_acc_get(&S, 3) - 7.0) < 1e-6);
}

static void test_ext_pin(void)
{
    /* ps.IR0/IR1 mirror the live (active-low) pin level: idle pins
     * read SET, including right after reset. */
    enum { C_IR1S = 47 };
    const uint32_t p[] = {
        e_alur(1, F_ADD, RC(7), RC(0), C_IR1S, RC_PLUS),/* if(ir1s) r7=1 */
        E_NOP, E_NOP, E_NOP,
        e_alur(1, F_ADD, RC(8), RC(0), C_IR1S, RC_PLUS),/* if(ir1s) r8=1 */
    };
    prog(p, 5);
    CHECK((S.ps & DSP3210_PS_IR0) != 0);
    CHECK((S.ps & DSP3210_PS_IR1) != 0);
    steps(1);
    CHECK(S.r[7] == 1);                 /* idle pin: ir1s is true */
    /* assert the pin for 3 slots: the request latches, and the guest
     * sees the pin asserted (ir1s false) for exactly those slots */
    dsp3210_ext_pulse(&S, DSP3210_VEC_EXT1, 3);
    CHECK((S.pending & (1u << 15)) != 0);
    steps(3);                           /* I2-I4 run inside the pulse */
    CHECK((S.ps & DSP3210_PS_IR1) == 0);/* still asserted during I4 */
    steps(1);                           /* I5: pulse expired */
    CHECK(S.r[8] == 1);                 /* ir1s true again at I5 */
    CHECK((S.ps & DSP3210_PS_IR1) != 0);

    /* an emr write with bit 0 set drops a latched-but-untaken EXT1
     * request without taking it */
    const uint32_t q[] = {
        e_add3(1, RC(1), RC(0), 1),                    /* r1 = 1 */
        e_mvior(1, W_SHORT, RC(1), 8),                 /* emr = r1 */
        e_set24(RC(2), 0x8000),
        e_mvior(1, W_SHORT, RC(2), 8),                 /* emr = 0x8000 */
        E_NOP, E_NOP,
    };
    prog(q, 6);
    dsp3210_request_interrupt(&S, DSP3210_VEC_EXT1);
    CHECK((S.pending & (1u << 15)) != 0);
    steps(6);
    CHECK((S.pending & (1u << 15)) == 0);   /* dropped, not taken */
    CHECK(S.level == DSP3210_LVL_BASE);
    CHECK(S.last_vector == -1);             /* never dispatched */
}

static void test_sio_obe_idle(void)
{
    /* With no SIO modelled the serial output buffer is vacuously
     * empty: obe ("obe=1, output buffer empty") must read true from
     * reset, or a guest waiting to send hangs forever. */
    enum { C_OBE = 35 };
    const uint32_t p[] = {
        e_alur(1, F_ADD, RC(9), RC(0), C_OBE, RC_PLUS), /* if(obe) r9=1 */
    };
    prog(p, 1);
    CHECK((S.ps & DSP3210_PS_OBE) != 0);
    steps(1);
    CHECK(S.r[9] == 1);
}

static void test_latency_settles_in_waiti(void)
{
    /* Core time passes while asleep: the DAU pipeline keeps clocking,
     * so a value written just before waiti is fully established by the
     * time an interrupt wakes the core. */
    const uint32_t p[] = {
        e_set24(RC(22), 0x100),                        /* evtp = 0x100 */
        e_set24(RC(1), 0x8000),
        e_mvior(1, W_SHORT, RC(1), 8),                 /* emr = 0x8000 */
        e_damac(1, 4, 0, 0, 0, 0, DF_ACC(1), DF_NOWR), /* a0 = a1 (=3) */
        0x9DE0040Au,                                   /* waiti */
        E_NOP,                                         /* latent */
        e_damac(3, 4, 0, 0, 2, DF_ACC(0), DF_ACC(0), DF_NOWR),
                                                       /* a2 = a0 * a0 */
        0x9D60040Au,                                   /* bkpt */
    };
    int i, st = 0;
    prog(p, 8);
    dsp3210_acc_set(&S, 1, 3.0);
    /* vector 15 (EXT1) quick slot at evtp + 0x78: just ireturn */
    dsp3210_poke(&S, 0x178, 4, E_IRETURN);
    for (i = 0; i < 64 && st != DSP3210_STEP_WAITI; i++)
        st = dsp3210_step(&S);
    CHECK(st == DSP3210_STEP_WAITI);
    for (i = 0; i < 5; i++)                            /* sleep slots */
        CHECK(dsp3210_step(&S) == DSP3210_STEP_WAITI);
    dsp3210_ext_pulse(&S, DSP3210_VEC_EXT1, 2);
    for (i = 0; i < 64; i++)
        if (dsp3210_step(&S) == DSP3210_STEP_BKPT)
            break;
    /* the multiplier must see the SETTLED a0 = 3, not a stale 0 */
    CHECK(fabs(dsp3210_acc_get(&S, 2) - 9.0) < 1e-6);
}

/* The Latency-1 store shadow must not swallow the address error a
 * misaligned DA store raises, and must not fabricate shadow bytes for
 * memory the embedder has taken over with hooks. */

static void test_da_store_misaligned_raises_aerr(void)
{
    const uint32_t p[] = {
        e_set24(RC(3), 0x102),                          /* misaligned! */
        e_damac(1, 5, 0, 0, 0, DF_ACC(1), DF_ACC(0), DF(3, 0)),
                                                /* *r3 = a0 = a0 + a1 */
        0x9D60040Au,                                    /* bkpt */
    };
    uint32_t v = 0xDEADBEEFu;
    int i;
    prog(p, 3);
    S.emr = 0xFFFF;                             /* unmask the address error */
    S.r[22] = 0x800;                            /* evtp */
    for (i = 0; i < 16; i++)                    /* every vector: bkpt */
        dsp3210_poke(&S, 0x800u + (uint32_t)i * 8, 4, 0x9D60040Au);
    dsp3210_acc_set(&S, 0, 1.0);
    dsp3210_acc_set(&S, 1, 2.0);
    run(40);
    CHECK(S.last_vector == DSP3210_VEC_AERR);   /* vector 4 was raised */
    CHECK(S.level == DSP3210_LVL_ERROR);        /* and dispatched */
    dsp3210_peek(&S, 0x100, 4, &v);
    CHECK(v == 0);                              /* the store was aborted */
}

static uint8_t hookmem[0x10000];

static uint32_t t_hook_read(void *ctx, uint32_t addr, int size, int *fault)
{
    uint32_t v = 0;
    int i;
    (void)ctx; (void)fault;
    for (i = 0; i < size; i++)                  /* big-endian */
        v |= (uint32_t)hookmem[(addr + (uint32_t)i) & 0xFFFFu]
             << (8 * (size - 1 - i));
    return v;
}

static void t_hook_write(void *ctx, uint32_t addr, uint32_t val, int size,
                         int *fault)
{
    int i;
    (void)ctx; (void)fault;
    for (i = 0; i < size; i++)
        hookmem[(addr + (uint32_t)i) & 0xFFFFu] =
            (uint8_t)(val >> (8 * (size - 1 - i)));
}

static void test_da_store_shadow_skipped_under_hooks(void)
{
    /* I1 stores a0 through r3; I2 reads the same word back one
     * instruction later.  The core cannot snapshot hook-backed memory,
     * so it must skip the shadow and read what the hook holds (the new
     * value) rather than overlay bytes from the unused built-in map. */
    const uint32_t p[] = {
        e_set24(RC(3), 0x200),
        e_damac(1, 4, 0, 0, 0, 0, DF_ACC(0), DF(3, 0)),  /* *r3 = a0 = a0 */
        e_damac(1, 4, 0, 0, 1, 0, DF(3, 0), DF_NOWR),    /* a1 = *r3 */
        0x9D60040Au,                                     /* bkpt */
    };
    int i;
    prog(p, 4);
    memset(hookmem, 0, sizeof hookmem);
    for (i = 0; i < 4; i++)
        t_hook_write(NULL, 4u * (uint32_t)i, p[i], 4, NULL);
    t_hook_write(NULL, 0x200, dsp3210_double_to_dsp32(9.0), 4, NULL);
    S.read_fn = t_hook_read;
    S.write_fn = t_hook_write;
    dsp3210_acc_set(&S, 0, 1.5);
    dsp3210_acc_set(&S, 1, 0.0);
    run(20);
    /* 1.5 = shadow correctly skipped; 0 would be a fabricated shadow
     * read out of the built-in array the embedder never populated */
    CHECK(fabs(dsp3210_acc_get(&S, 1) - 1.5) < 1e-9);
    S.read_fn = NULL;
    S.write_fn = NULL;
}

static void test_da_underflow_at_e0(void)
{
    /* [IM §7.5.3.4] Underflow is a NONZERO result below 1*2^-127, which
     * includes a product whose biased exponent normalises to exactly 0:
     * |v| in [2^-128, 2^-127).  Operand exponents 0x2C + 0x54 - 0x80 = 0
     * with |M1*M2| in [1,2), so the result must flush to zero with BOTH
     * Z and U set (and request the vector-5 error when unmasked) — not
     * read as a clean zero. */
    const uint32_t p[] = {
        e_damac(3, 4, 0, 0, 3, DF(6, 0), DF(5, 0), DF_NOWR), /* a3 = *r5 * *r6 */
    };
    prog(p, 1);
    S.r[5] = 0x100;
    S.r[6] = 0x110;
    dsp3210_poke(&S, 0x100, 4, 0xfad5b92cu);   /* M = -1.04, e = 0x2C */
    dsp3210_poke(&S, 0x110, 4, 0xf3f3e554u);   /* M = -1.09, e = 0x54 */
    steps(1);
    CHECK(dsp3210_acc_get(&S, 3) == 0.0);
    CHECK((S.ps & DSP3210_PS_Z) != 0);
    CHECK((S.ps & DSP3210_PS_U) != 0);
    CHECK((S.ps & DSP3210_PS_V) == 0);
    CHECK((S.ps & DSP3210_PS_N) == 0);
    /* a true zero result still reads Z-only: 0.0 * X */
    const uint32_t q[] = {
        e_damac(3, 4, 0, 0, 2, DF(6, 0), DF(5, 0), DF_NOWR),
    };
    prog(q, 1);
    S.r[5] = 0x100;
    S.r[6] = 0x110;
    dsp3210_poke(&S, 0x100, 4, 0);             /* zero operand */
    steps(1);
    CHECK(dsp3210_acc_get(&S, 2) == 0.0);
    CHECK((S.ps & DSP3210_PS_Z) != 0);
    CHECK((S.ps & DSP3210_PS_U) == 0);
}

static void test_da_dirty_zero_operands(void)
{
    /* A zero-exponent accumulator (e.g. an integer-lane deposit whose
     * unpredictable exponent is 0) is a dirty zero and reads as zero in
     * every operand position [IM §3.3.3]: round() of it is a clean zero
     * (Z, no U), and as an adder input it contributes nothing. */
    const uint32_t p[] = {
        e_daspec(3, 3, DF_ACC(1), DF_NOWR),    /* a3 = int16(a1): dirty a3 */
        e_daspec(4, 2, DF_ACC(3), DF_NOWR),    /* a2 = round(a3) */
    };
    prog(p, 2);
    steps(2);
    CHECK(dsp3210_acc_get(&S, 2) == 0.0);
    CHECK((S.ps & DSP3210_PS_Z) != 0);
    CHECK((S.ps & DSP3210_PS_U) == 0);
}

static void test_da_negated_boundary_underflows(void)
{
    /* -(1 * 2^-127): the negation of the smallest representable positive
     * lands in the unrepresentable gap (negative magnitudes start at
     * (1+2^-31) * 2^-127), so a1 = -a0 must flush to zero with U set
     * [IM §7.5.3.4] — the negated value is an internal datapath value,
     * not a stored dirty zero. */
    const uint32_t p[] = {
        e_damac(1, 4, 1, 0, 1, 0, DF_ACC(0), DF_NOWR),   /* a1 = -a0 */
    };
    prog(p, 1);
    dsp3210_acc_set(&S, 0, ldexp(1.0, -127));
    steps(1);
    CHECK(dsp3210_acc_get(&S, 1) == 0.0);
    CHECK((S.ps & DSP3210_PS_Z) != 0);
    CHECK((S.ps & DSP3210_PS_U) != 0);
}

int main(void)
{
    test_set24_shiftor();
    test_pc_reads_plus8();
    test_add_flags();
    test_sub_borrow_and_negate();
    test_delay_slot();
    test_back_to_back_branches();
    test_call_return();
    test_call24_goto24();
    test_incr_decr_sp();
    test_conditional_alu();
    test_goto_loop();
    test_do_loops();
    test_moves_and_endianness();
    test_direct_moves_window();
    test_io_registers();
    test_waiti_bkpt();
    test_illegal_opcode_error();
    test_interrupt_ireturn();
    test_waiti_wakeup();
    test_address_error();
    test_cradd_rotates();
    test_shifts();
    test_da_fadd_store();
    test_da_mult_acc();
    test_da_tap();
    test_da_int_float();
    test_da_int_lane();
    test_da_ieee_dsp();
    test_da_seed();
    test_da_ic_oc();
    test_da_ifalt();
    test_dsp32_format();
    test_da_store_thru_y();
    test_da_mult_latency();
    test_da_write_latency();
    test_da_cond_latency();
    test_ext_pin();
    test_sio_obe_idle();
    test_latency_settles_in_waiti();
    test_da_store_misaligned_raises_aerr();
    test_da_store_shadow_skipped_under_hooks();
    test_da_underflow_at_e0();
    test_da_dirty_zero_operands();
    test_da_negated_boundary_underflows();

    if (failures) {
        printf("%d FAILURE(S)\n", failures);
        return 1;
    }
    printf("all tests passed\n");
    return 0;
}
