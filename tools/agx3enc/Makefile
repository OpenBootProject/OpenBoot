# agx3enc: library + host tests. `make` builds libagx3enc.a and the tests; `make test` runs them (needs the corpus TSVs from tests/export_corpus.py).
# `make heldout` derives the layout from half A of the capture shaders only (gen/probe_driver.py --half A -> $(CORPUS)/layout-halfA.tsv, fit on capture-A.tsv) and measures
# it on half B and on the hardware-passing kernels (build-heldout/). `make sweep` runs the random operand sweep (needs sweep.tsv from gen/sweep.py).
CC ?= clang
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
CORPUS ?= ./scratch/agx3enc-corpus
TSV ?= ../agx3c/enc/data/agx3-encodings.tsv
EXTRA_TSV ?=
FIT ?=
B ?= build
GENFLAGS ?= $(TSV) $(EXTRA_TSV) --names $(CORPUS)/idnames.tsv $(FIT)
OBJ = $(B)/agx3enc.o $(B)/agx3enc_text.o $(B)/agx3enc_data.o
INC = -Iinclude -Isrc -I$(B)

# default: the port of Apple's encoder (Makefile.port; data < 4 MB). The fitted encoder (29.6 MB generated data) stays as a comparison target: `make fit`.
all: port
port:
	$(MAKE) -f Makefile.port all
fit: $(B)/libagx3enc.a $(B)/test_corpus

$(B)/agx3enc_data.c: gen/gen_data.py $(TSV) $(EXTRA_TSV)
	mkdir -p $(B)
	python3 gen/gen_data.py $(B) $(GENFLAGS)

$(B)/%.o: src/%.c src/agx3enc_tab.h include/agx3enc.h $(B)/agx3enc_data.c
	$(CC) $(CFLAGS) $(INC) -c $< -o $@
$(B)/agx3enc_data.o: $(B)/agx3enc_data.c src/agx3enc_tab.h
	$(CC) $(CFLAGS) $(INC) -c $< -o $@
$(B)/libagx3enc.a: $(OBJ)
	ar rcs $@ $^
$(B)/test_corpus: tests/test_corpus.c $(B)/libagx3enc.a
	$(CC) $(CFLAGS) $(INC) $< $(B)/libagx3enc.a -o $@

test: fit
	$(B)/test_corpus rt -t $(B)/rt_ids.tsv -m $(B)/rt_mismatch.tsv $(CORPUS)/capture.tsv $(CORPUS)/ktab.tsv
	$(B)/test_corpus cmp -t $(B)/cmp_ids.tsv -m $(B)/cmp_mismatch.tsv $(CORPUS)/compiler.tsv $(CORPUS)/ktab.tsv

sweep: fit
	$(B)/test_corpus cmp -t $(B)/sw_ids.tsv -m $(B)/sw_mismatch.tsv $(CORPUS)/sweep.tsv

heldout:
	$(MAKE) B=build-heldout TSV=$(CORPUS)/layout-halfA.tsv EXTRA_TSV= FIT="--fit $(CORPUS)/capture-A.tsv" all
	@echo "== in sample: capture half A"; build-heldout/test_corpus rt -m build-heldout/rt_A.tsv $(CORPUS)/capture-A.tsv
	@echo "== held out: capture half B"; build-heldout/test_corpus rt -t build-heldout/rt_B_ids.tsv -m build-heldout/rt_B.tsv $(CORPUS)/capture-B.tsv
	@echo "== held out: hardware-passing kernels"; build-heldout/test_corpus rt -m build-heldout/rt_K.tsv $(CORPUS)/ktab-pass.tsv

clean:
	rm -rf build/*.o build/*.a build/test_corpus build-heldout
