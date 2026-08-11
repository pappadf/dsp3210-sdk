# Differential cross-check of dsp3210dis against the dsp3210-sail formal
# model.  Not part of the default build/test: it needs two external things,
# supplied by the caller —
#
#   DSP3210_SAIL  a checkout of the dsp3210-sail project
#   sail          the Sail compiler on PATH (or SAIL=/path/to/sail),
#                 used indirectly via dsp3210-sail's own Makefile
#
# Usage:
#   make DSP3210_SAIL=/path/to/dsp3210-sail        # build + run (~80 s)
#   ./sweep --exhaustive                            # all 2^32 words (~2.5 h)

SAIL     ?= sail
SAIL_DIR := $(shell $(SAIL) -dir)

run: sweep lockstep
	./sweep
	./lockstep

# lockstep co-simulation against the exact-DAU emulator core
lockstep: lockstep.c ../dsp3210emu/dsp3210_emu.c ../dsp3210dis/dsp3210_dis.c model
ifndef DSP3210_SAIL
	$(error set DSP3210_SAIL=/path/to/dsp3210-sail)
endif
	cc -O2 -DDSP3210_DAU_EXACT -I $(SAIL_DIR)/lib -I $(DSP3210_SAIL)/build \
	   -I ../dsp3210dis -I ../dsp3210emu \
	   lockstep.c ../dsp3210emu/dsp3210_emu.c ../dsp3210dis/dsp3210_dis.c \
	   $(DSP3210_SAIL)/build/dsp3210_model.c \
	   $(wildcard $(SAIL_DIR)/lib/*.c) -lgmp -lm -o $@

sweep: sweep.c ../dsp3210dis/dsp3210_dis.c model
ifndef DSP3210_SAIL
	$(error set DSP3210_SAIL=/path/to/dsp3210-sail)
endif
	cc -O2 -I $(SAIL_DIR)/lib -I $(DSP3210_SAIL)/build -I ../dsp3210dis \
	   sweep.c ../dsp3210dis/dsp3210_dis.c $(DSP3210_SAIL)/build/dsp3210_model.c \
	   $(wildcard $(SAIL_DIR)/lib/*.c) -lgmp -o $@

# ask the Sail project to (re)generate its embeddable C model
model:
ifndef DSP3210_SAIL
	$(error set DSP3210_SAIL=/path/to/dsp3210-sail)
endif
	$(MAKE) -C $(DSP3210_SAIL) build/dsp3210_model.c

clean:
	rm -f sweep lockstep

.PHONY: run model clean
