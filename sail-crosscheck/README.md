# sail-crosscheck — differential validation against a formal model

Cross-checks this SDK, word for word and instruction by instruction,
against **[dsp3210-sail](https://github.com/pappadf/dsp3210-sail)** — an
independent formal specification of the DSP3210 written in
[Sail](https://github.com/rems-project/sail) from the Information
Manual, compiled to C.

The SDK's own test suites are thorough but self-referential: the assembler,
disassembler and emulator were written by the same hands from the same
reading of the manual, so a shared misreading passes every internal test.
A second, independent transcription of the manual is what breaks that
symmetry — each implementation validates the other, and every divergence
is adjudicated against the Information Manual itself, never by assuming
either implementation is right.

## The two harnesses

**`sweep`** — decoder equivalence: both decoders run over the same
instruction words and must agree byte-for-byte on assembler text and the
OK/ILLEGAL/RESERVED classification.  The default sweep covers ~37.5M
structured + fuzzed words; `--exhaustive` covers all 2^32 words (~2.5 h).

**`lockstep`** — execution equivalence against the exact-DAU core
(`-DDSP3210_DAU_EXACT`): both implementations are reset identically,
loaded with the same program and data, and stepped one instruction at a
time, comparing pc, r1-r22, all flags, pcw/dauc/ctr/emr, processing
level, all four accumulators as raw (mantissa+guard, exponent) pairs, and
the data region of memory.  Programs: directed tests (control flow,
do-loops, an interrupt/ireturn round trip), micro-tests for the Latency-1
write shadow crossed with misaligned pointers, targeted probes for
round()/cancellation corner cases, and constrained-random bursts mixing
CA ALU/moves with DA multiply-accumulates and special functions over
pre-pointed data regions.

## Running

Needs a dsp3210-sail checkout and the `sail` compiler on PATH:

```sh
make DSP3210_SAIL=/path/to/dsp3210-sail    # build + run both harnesses
./sweep --exhaustive                        # all 2^32 words
./lockstep <bursts> [seed]                  # more random lockstep
```

Not part of the default top-level `make`/`make test`, because it depends
on an external project.

## Status

- `sweep`: 37,554,432 words, **0 mismatches**.
- `lockstep`: 300k+ steps across directed + micro + probe + 4000 random
  bursts, **0 mismatches**.

## Corrections this comparison produced

**In the SDK — a cluster of DAU boundary defects around zero and the
underflow gap**, all adjudicated against the IM and fixed here, with
regression tests (`test_da_underflow_at_e0`,
`test_da_dirty_zero_operands`, `test_da_negated_boundary_underflows`)
exercised on both DAU cores.  Items 1, 3 and 4 are independently
observable — reverting any of them fails the unit tests, and reverting
the exact-core fixes makes `lockstep` diverge from the model within a few
hundred bursts.  Item 2 is not: see the note under it.

1. *Exact core, underflow at biased exponent 0.*  IM §7.5.3.4 defines
   underflow as a nonzero result below the representable range, which
   includes results normalising to biased exponent exactly 0
   (|v| ∈ [2⁻¹²⁸, 2⁻¹²⁷)).  `da_flags` guarded its range check with
   `res.e != 0`, reading such results as a clean zero (Z, no U) instead
   of an underflow (Z + U + the vector-5 error when unmasked).  Repro:
   `a3 = *r5 * *r6` with `*r5 = 0xfad5b92c`, `*r6 = 0xf3f3e554`.
2. *Exact core, `round()` of a dirty-zero accumulator.*  A zero-exponent
   accumulator (an integer-lane deposit) is a dirty zero and reads as
   zero in every operand position [IM §3.3.3]; `acc_round` processed its
   raw lane bits instead of flushing.  **Defensive only, given item 3:**
   `acc_round`'s single call site takes `da_adder(&Y)`, and item 3 makes
   `da_adder` flush every zero-exponent operand to a clean zero, so
   `acc_round` can no longer be reached with `e == 0` and a nonzero
   mantissa.  Reverting this hunk alone changes no observable behaviour
   (the unit suite and 300k+ lockstep steps across two seeds still
   pass); it is kept so `acc_round` stays correct in isolation should a
   non-flushing caller ever be added.
3. *Exact core, operand flush vs internal values.*  The dirty-zero flush
   belongs at the operand READ (now in `da_adder` and the fmt-2/3 aM
   path); `dau_add`'s zero test is now on the mantissa, so a legitimate
   internal value at exponent ≤ 0 — e.g. `-a0` where a0 = 1×2⁻¹²⁷, whose
   negation falls into the unrepresentable gap — survives into the adder
   and underflows properly instead of being silently swallowed as a
   zero.
4. *Approximate core, asymmetric underflow bound.*  The negative range
   starts at (1+2⁻³¹)×2⁻¹²⁷ [IM §7.5.3.4], so −(1×2⁻¹²⁷) is an
   underflow; the sign-agnostic `fabs(res) < 2^-127` test missed it.

**In the Sail model** the same comparison adjudicated (against the IM)
several points where the model was initially wrong and the SDK right —
16-bit flag lanes, short logical-shift zero-extension, the adder's
S-operand normalization invariant [IM §8.2.3], dirty-zero flushes on the
accumulator store path [IM §3.3.3], oldest-wins overlap semantics for
the Latency-1 write shadow, and the pcsh/irsh interrupt-resume
convention [IM §7.5.1].  With both sides corrected, the implementations
corroborate each other everywhere the IM speaks — 37.5M-word decoder
sweep and 300k+ lockstep steps with zero mismatches and zero
tolerances.
