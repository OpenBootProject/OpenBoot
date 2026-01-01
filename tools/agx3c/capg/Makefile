# capture session G byte test (needs the agx3cc build of tools/agx3c/native in OUT)
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
NAT  := $(abspath $(HERE)../native)/
OUT  ?= ./scratch/agx-capgc-build/native
ENC  := $(abspath $(HERE)../../agx3enc)/
$(OUT)/test_capg_bytes: $(HERE)tests/test_capg_bytes.c $(OUT)/libagx3c-dxil.a
	@$(CC) -O1 -g -I$(NAT) -I$(NAT)../be -I$(ENC)src/port $< $(OUT)/obj/native/agx3c_emit.o $(OUT)/obj/native/agx3c_mctab.o $(OUT)/obj/native/agx3c_texenc.o $(OUT)/enc/*.o -o $@ -lm
# every tests/capg_rows*.tsv is run (a new round adds its file, no line to edit here; the gate's capg baseline lists the rows that must stay)
ROWS := $(sort $(wildcard $(HERE)tests/capg_rows*.tsv))
test: $(OUT)/test_capg_bytes
	@for f in $(ROWS); do $(OUT)/test_capg_bytes $$f || exit 1; done
