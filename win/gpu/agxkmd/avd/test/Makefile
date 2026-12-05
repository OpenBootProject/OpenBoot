# Host test of the avdkmd core (fake MMIO, fake DMA memory, fake M3 that walks the DART tables). `make -C win/avdkmd/test check` builds, generates the A3
# vectors with the Python tools and runs it. data/seq5.h264 = the first 5 pictures (I P B P B) of the JVT conformance stream CABA3_SVA_B (A4a). The A3 vectors need python3 only (PyAV is needed just for the reference md5, not for the tests).
CORE = ../agx_avd_mirror.c ../core/avd_dart.c ../core/avd_dec.c ../core/avd_core.c ../core/avd_power.c ../core/avd_fw.c ../core/avd_mbox.c ../core/avd_tunables.c ../core/avd_vp9.c ../core/avd_vp9_tables.c ../core/avd_av1.c
DATA = obj-data
HDRS = ../agx_avd_mirror.h ../agx_avd_abi.h ../core/avd_core.h ../core/avd_hw.h ../core/avd_ioctl.h ../core/avd_dart.h ../core/avd_vp9.h ../core/avd_av1.h ../tool/avd_job.h ../tool/avd_v9_job.h ../tool/avd_a1_job.h
avd_host_test: avd_host_test.c $(CORE) $(HDRS)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -DAVD_HOST=1 -o $@ avd_host_test.c $(CORE)
$(DATA)/expect_fp.bin: data/au0.h264 ../gen/a3_prep.py ../gen/a3_expect.py ../gen/h264_fp.py ../gen/fp_check.py
	python3 ../gen/a3_prep.py data/au0.h264 $(DATA) > /dev/null
	python3 ../gen/a3_expect.py $(DATA) $(DATA)
SEQ = obj-seq
$(SEQ)/seq.txt: data/seq5.h264 ../gen/a4_prep.py ../gen/h264_fp.py ../gen/fp_check.py
	python3 ../gen/a4_prep.py data/seq5.h264 $(SEQ) --frames 5 > /dev/null
# VP9 (AVD.md "VP9 driver build"): jobs from the libvpx test vectors in data/*.webm (golden mode: pseudo-random count buffers + the probabilities vp9_fp.py derives from them)
V9 = obj-v9
PY ?= $(shell python3 -c 'import av' 2>/dev/null && echo python3 || echo ./scratch/avd-venv/bin/python)
V9GEN = ../gen/vp9_prep.py ../gen/vp9_fp.py ../gen/vp9_tables.py
$(V9)/golden.txt: ../gen/vp9_golden.py ../gen/vp9_fp.py
	mkdir -p $(V9)
	$(PY) ../gen/vp9_golden.py $@
$(V9)/fp/seq.txt: data/vp90-2-07-frame_parallel.webm $(V9GEN)
	$(PY) ../gen/vp9_prep.py $< $(V9)/fp --frames 11 --golden --no-ref > /dev/null
$(V9)/q16/seq.txt: data/vp90-2-00-quantizer-16.webm $(V9GEN)
	$(PY) ../gen/vp9_prep.py $< $(V9)/q16 --frames 2 --golden --no-ref > /dev/null
$(V9)/s66/seq.txt: data/vp90-2-02-size-66x66.webm $(V9GEN)
	$(PY) ../gen/vp9_prep.py $< $(V9)/s66 --frames 11 --golden --no-ref > /dev/null
$(V9)/intra/seq.txt: data/vp90-2-16-intra-only.webm $(V9GEN)
	$(PY) ../gen/vp9_prep.py $< $(V9)/intra --frames 10 --golden --no-ref > /dev/null
V9JOBS = $(V9)/golden.txt $(V9)/fp/seq.txt $(V9)/q16/seq.txt $(V9)/s66/seq.txt $(V9)/intra/seq.txt

# AV1 (AVD.md "AV1 driver build"): jobs from the libaom test vectors in data/*.ivf; the default CDF images are data/av1cdf (av1_cdf.py output, plugin 26A434 under unicorn)
A1 = obj-a1
A1GEN = ../gen/av1_prep.py ../gen/av1_fp.py ../gen/av1_cdf.py
$(A1)/plan.txt: $(A1GEN)
	mkdir -p $(A1)
	python3 ../gen/av1_prep.py --plan-cases $@
$(A1)/cmd.txt: $(A1GEN)
	mkdir -p $(A1)
	python3 ../gen/av1_prep.py --cmd-cases $@
$(A1)/s66/seq.txt: data/av1-1-b8-01-size-66x66.ivf $(A1GEN)
	python3 ../gen/av1_prep.py $< $(A1)/s66 --frames 2 --cdf-dir data/av1cdf --no-ref > /dev/null
$(A1)/mfmv/seq.txt: data/av1-1-b8-06-mfmv.ivf $(A1GEN)
	python3 ../gen/av1_prep.py $< $(A1)/mfmv --frames 4 --cdf-dir data/av1cdf --no-ref > /dev/null
$(A1)/mv/seq.txt: data/av1-1-b8-05-mv.ivf $(A1GEN)
	python3 ../gen/av1_prep.py $< $(A1)/mv --frames 5 --cdf-dir data/av1cdf --no-ref > /dev/null
A1JOBS = $(A1)/plan.txt $(A1)/cmd.txt $(A1)/s66/seq.txt $(A1)/mfmv/seq.txt $(A1)/mv/seq.txt

check: avd_host_test $(DATA)/expect_fp.bin $(SEQ)/seq.txt $(V9JOBS) $(A1JOBS)
	python3 ../gen/h264_fp.py --selftest > /dev/null
	python3 ../gen/fp_check.py $(DATA) > /dev/null
	./avd_host_test $(DATA) $(SEQ) $(V9) $(A1)
.PHONY: check
