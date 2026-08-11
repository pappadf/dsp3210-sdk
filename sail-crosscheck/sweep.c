/*
 * sweep.c — differential decoder-equivalence sweep against dsp3210-sail
 *
 * Cross-checks this SDK's reference disassembler against the independent
 * dsp3210-sail formal model (a Sail specification of the DSP3210, written
 * from the Information Manual, compiled to C).  Both decoders run over the
 * same instruction words and must produce byte-identical assembler text and
 * an identical OK/ILLEGAL/RESERVED classification.
 *
 * The value of the comparison rests on the two projects being independent
 * transcriptions of the manual; the Sail model is a separate checkout
 * supplied at build time (see the Makefile here).
 *
 * Sweep layers:
 *   A. every opcode (top 6 bits) x every low halfword, mid bits patterned
 *   B. every opcode x every value of bits 25..10, low bits patterned
 *   C. xorshift-fuzzed random words (deterministic seed)
 * --exhaustive replaces them with all 2^32 words (~2.5 h).
 */

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sail.h"
#include "rts.h"
#include "dsp3210_model.h"     /* generated from the Sail model */
void model_init(void);
void model_fini(void);
#include "dsp3210_dis.h"

static uint64_t checked, mismatched;
static sail_string sail_text;

static void check_word(uint32_t w)
{
    dsp3210_insn ins;
    int st = dsp3210_disassemble(w, 0, &ins);
    char sc = (st == DSP3210_OK) ? 'O' : (st == DSP3210_ILLEGAL) ? 'I' : 'R';

    zdis(&sail_text, (uint64_t)w);
    if (sail_text[0] != sc || strcmp(sail_text + 1, ins.text) != 0) {
        if (mismatched < 40)
            printf("MISMATCH %08" PRIx32 "\n  sdk:  [%c] %s\n  sail: [%c] %s\n",
                   w, sc, ins.text, sail_text[0], sail_text + 1);
        mismatched++;
    }
    checked++;
}

int main(int argc, char **argv)
{
    model_init();
    CREATE(sail_string)(&sail_text);

    /* --exhaustive: every one of the 2^32 instruction words (~2.5 h) */
    if (argc > 1 && strcmp(argv[1], "--exhaustive") == 0) {
        uint32_t w = 0;
        do {
            check_word(w);
            if ((w & 0x0FFFFFFF) == 0x0FFFFFFF)
                fprintf(stderr, "  ... %08" PRIx32 ": %" PRIu64 " mismatches\n",
                        w, mismatched);
            w++;
        } while (w != 0);
        KILL(sail_string)(&sail_text);
        model_fini();
        printf("exhaustive sweep: %" PRIu64 " words, %" PRIu64 " mismatches -> %s\n",
               checked, mismatched, mismatched ? "FAIL" : "PASS");
        return mismatched != 0;
    }

    /* Layer A: opcode x low halfword, bits 25..16 patterned */
    static const uint32_t mid[] = { 0x000, 0x2AA, 0x155, 0x3FF };
    for (uint32_t op = 0; op < 64; op++)
        for (unsigned mi = 0; mi < sizeof mid / sizeof *mid; mi++)
            for (uint32_t lo = 0; lo <= 0xFFFF; lo++)
                check_word((op << 26) | (mid[mi] << 16) | lo);
    fprintf(stderr, "layer A done: %" PRIu64 " words, %" PRIu64 " mismatches\n",
            checked, mismatched);

    /* Layer B: opcode x bits 25..10, low 10 bits patterned */
    static const uint32_t lo10[] = { 0x000, 0x155, 0x2AA, 0x3FF };
    for (uint32_t op = 0; op < 64; op++)
        for (unsigned li = 0; li < sizeof lo10 / sizeof *lo10; li++)
            for (uint32_t mid16 = 0; mid16 <= 0xFFFF; mid16++)
                check_word((op << 26) | (mid16 << 10) | lo10[li]);
    fprintf(stderr, "layer B done: %" PRIu64 " words, %" PRIu64 " mismatches\n",
            checked, mismatched);

    /* Layer C: deterministic xorshift fuzz */
    uint32_t x = 0x2545F491;
    for (uint32_t i = 0; i < 4u * 1000 * 1000; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        check_word(x);
    }

    KILL(sail_string)(&sail_text);
    model_fini();

    printf("sweep: %" PRIu64 " words checked, %" PRIu64 " mismatches -> %s\n",
           checked, mismatched, mismatched ? "FAIL" : "PASS");
    return mismatched != 0;
}
