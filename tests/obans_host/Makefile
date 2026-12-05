# Host tests of win/storage/obans/core, the Storport-independent core of the Windows miniport. One binary per group: build/test_obans_<group> from
# test_obans_<group>.c, the shared runner (the dbg_host one), the rig and the core. The end-to-end groups link the real mediator
# (openboot/src/nvme_med*.c) and tests/dbg_host/fake_ans.c. The write group is a write build (core and mediator); every other group is NO_WRITE.
CC := clang
OB := ../../win/storage/obans/core
M := ../../openboot/src
H := ../dbg_host
TOOLS := ../../win/storage/obans/tools
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function \
	-fsanitize=undefined -fsanitize-trap=undefined -DDBG_HOST -I$(OB) -I$(TOOLS) -I../../win/storage/obans/storport -I$(M) -I../../include -I$(H) -I.

GROUPS := contract start scsi prp tags guard gate irq rdbench
CORE := $(OB)/obans_core.c $(OB)/obans_scsi.c $(OB)/obans_prp.c $(OB)/obans_tags.c $(OB)/obans_guard.c
MED := $(M)/nvme_tcb.c $(M)/nvme_med.c $(M)/nvme_med_io.c $(M)/nvme_med_guard.c $(M)/nvme_med_wlog.c $(M)/nvme_gpt.c $(M)/dbg/dbg_util.c $(H)/fake_mem.c $(H)/fake_ans.c
SUPPORT := test_main.c obans_rig.c $(MED) $(CORE)

# every group is a NO_WRITE build except write
build/test_obans_%: CFLAGS += -DNVME_NO_WRITE=1
build/test_obans_write: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\" -DOBANS_WRITE_GATE_ID=\"hosttest\"

# the groups that do not assume a read-only core (scsi does: it expects WRITE refused and SYNCHRONIZE CACHE a no-op) run a second time as a write build
WGROUPS := contract start prp tags guard gate irq

.PHONY: test nowrite pure writesuite native-pure release nolba
test: $(addprefix build/test_obans_,$(GROUPS)) build/test_obans_write $(addprefix build/w/test_obans_,$(WGROUPS)) build/test_obans_native build/w/test_obans_native
	@set -e; for g in $(GROUPS) write native; do build/test_obans_$$g; done
	@build/w/test_obans_native
	@$(MAKE) --no-print-directory writesuite nowrite pure native-pure release nolba
	@echo "obans_host: ALL PASS"

writesuite:
	@set -e; for g in $(WGROUPS); do build/w/test_obans_$$g; done

define compile
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
endef

build/test_obans_contract: test_obans_contract.c test_main.c
	$(compile)
# the native transport (OBANS_NATIVE): the core without the mediator, against the register-level fake of nrig.c
NCORE := $(OB)/obans_core.c $(OB)/obans_scsi.c $(OB)/obans_prp.c $(OB)/obans_tags.c $(OB)/obans_guard.c $(OB)/obans_native.c $(OB)/ans_rtkit.c
build/test_obans_native: CFLAGS += -DOBANS_NATIVE=1
build/test_obans_native: test_obans_native.c test_main.c nrig.c $(NCORE)
	$(compile)
build/w/test_obans_native: CFLAGS += -DOBANS_NATIVE=1
build/w/test_obans_native: test_obans_native.c test_main.c nrig.c $(NCORE)
	@mkdir -p build/w
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
build/test_obans_%: test_obans_%.c $(SUPPORT)
	$(compile)
build/w/test_obans_%: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\" -DOBANS_WRITE_GATE_ID=\"hosttest\"
build/w/test_obans_contract: test_obans_contract.c test_main.c
	@mkdir -p build/w
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
build/w/test_obans_%: test_obans_%.c $(SUPPORT)
	@mkdir -p build/w
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
# rdbench_core needs only the bench's LBA generator (and the tag pool it sits beside), not the rig or the mediator
build/test_obans_rdbench: test_rdbench.c test_main.c $(TOOLS)/rdbench_core.c $(M)/nvme_bench_core.c $(M)/nvme_tcb.c
	$(compile)

# a default build links no NVMe WRITE or FLUSH builder; a write build does (so the check cannot pass on an empty object)
nowrite:
	@mkdir -p build/obj build/objw
	@for f in $(CORE); do $(CC) $(CFLAGS) -DNVME_NO_WRITE=1 -c -o build/obj/$$(basename $$f .c).o $$f; \
		$(CC) $(CFLAGS) -UNVME_NO_WRITE -DOBANS_WRITE_GATE_ID=\"hosttest\" -c -o build/objw/$$(basename $$f .c).o $$f; done
	@! nm build/obj/*.o | grep -E ' [TtDdRr] obans_io_(write|flush)'
	@nm build/objw/*.o | grep -q ' T obans_io_write'
	@nm build/objw/*.o | grep -q ' T obans_io_flush'
	@$(CC) $(CFLAGS) -DNVME_NO_WRITE=1 -c -o build/obj/obans_mode.o ../../win/storage/obans/storport/obans_mode.c
	@$(CC) $(CFLAGS) -UNVME_NO_WRITE -DOBANS_WRITE_GATE_ID=\"hosttest\" -c -o build/objw/obans_mode.o ../../win/storage/obans/storport/obans_mode.c
	@! nm build/obj/obans_mode.o | grep -q obans_write_gate
	@nm build/objw/obans_mode.o | grep -q ' R obans_write_gate'
	@strings build/objw/obans_mode.o | grep -qx 'obans-write-gate=hosttest'
	@echo "obans nowrite: no obans_io_write/obans_io_flush in the default objects, both in the write build; the gate text only in the write build"

# the core references nothing but memcpy, memset and memcmp, and keeps no writable data
pure:
	@mkdir -p build/pure
	@for f in $(CORE); do clang -std=gnu11 -O1 -Wall -Werror -DNVME_NO_WRITE=1 -I$(OB) -I../../include -c -o build/pure/$$(basename $$f .c).o $$f; done
	@ld -r -o build/pure/all.o build/pure/obans_*.o
	@bad=$$(nm -u build/pure/all.o | awk 'NF==2 && $$2 !~ /^(memcpy|memset|memcmp)$$/ {print $$2}'); test -z "$$bad" || { echo "obans pure: undefined $$bad"; exit 1; }
	@! nm build/pure/all.o | grep -E ' [DdBb] '
	@echo "obans pure: only memcpy/memset/memcmp referenced, no writable data"

# the native core: the same two rules. A default build holds no WRITE or FLUSH builder, a write build does; nothing but mem* is referenced, no writable data
NPURE := clang -std=gnu11 -O1 -Wall -Werror -DOBANS_NATIVE=1 -I$(OB) -I../../include -c
native-pure:
	@mkdir -p build/npure build/npurew
	@for f in $(NCORE); do $(NPURE) -DNVME_NO_WRITE=1 -o build/npure/$$(basename $$f .c).o $$f || exit 1; \
		$(NPURE) -DOBANS_WRITE_GATE_ID=\"hosttest\" -o build/npurew/$$(basename $$f .c).o $$f || exit 1; done
	@! nm build/npure/*.o | grep -E ' [TtDdRr] obans_io_(write|flush)'
	@nm build/npurew/*.o | grep -q ' T obans_io_write'
	@nm build/npurew/*.o | grep -q ' T obans_io_flush'
	@ld -r -o build/npure/all.o build/npure/obans_*.o build/npure/ans_rtkit.o
	@bad=$$(nm -u build/npure/all.o | awk 'NF==2 && $$2 !~ /^(memcpy|memset|memcmp)$$/ {print $$2}'); test -z "$$bad" || { echo "obans native pure: undefined $$bad"; exit 1; }
	@! nm build/npure/all.o | grep -E ' [DdBb] '
	@echo "obans native pure: no WRITE/FLUSH builder in the default objects, both in the write build; only mem* referenced, no writable data"

# The release profile (OBANS_RELEASE=1: no gate id; the mediator side keeps its own gate until the migration ends): the groups that run as a write build run again
# as the release one. The core is compiled with no marker but the profile, the object holds obans-profile=release and no gate text, and nothing in the
# core, the driver glue or the build names a disk address: the window is only the info page's.
RGROUPS := $(WGROUPS) write
build/r/test_obans_%: CFLAGS += -UNVME_NO_WRITE -UOBANS_WRITE_GATE_ID -DNVME_WRITE_GATE_ID=\"hosttest\" -DOBANS_RELEASE=1
build/r/test_obans_contract: test_obans_contract.c test_main.c
	@mkdir -p build/r
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
build/r/test_obans_%: test_obans_%.c $(SUPPORT)
	@mkdir -p build/r
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
build/r/test_obans_native: CFLAGS += -DOBANS_NATIVE=1
build/r/test_obans_native: test_obans_native.c test_main.c nrig.c $(NCORE)
	@mkdir -p build/r
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
release: $(addprefix build/r/test_obans_,$(RGROUPS) native)
	@set -e; for g in $(RGROUPS) native; do build/r/test_obans_$$g; done
	@mkdir -p build/robj
	@for f in $(CORE); do $(CC) $(CFLAGS) -UNVME_NO_WRITE -DOBANS_RELEASE=1 -c -o build/robj/$$(basename $$f .c).o $$f; done
	@nm build/robj/*.o | grep -q ' T obans_io_write'
	@nm build/robj/*.o | grep -q ' T obans_io_flush'
	@$(CC) $(CFLAGS) -UNVME_NO_WRITE -DOBANS_RELEASE=1 -c -o build/robj/obans_mode.o ../../win/storage/obans/storport/obans_mode.c
	@nm build/robj/obans_mode.o | grep -q ' R obans_profile'
	@! nm build/robj/obans_mode.o | grep -q obans_write_gate
	@strings build/robj/obans_mode.o | grep -qx 'obans-profile=release'
	@! strings build/robj/obans_mode.o | grep -q 'obans-write-gate'
	@! $(CC) $(CFLAGS) -UNVME_NO_WRITE -DOBANS_RELEASE=1 -DOBANS_WRITE_GATE_ID=\"x\" -fsyntax-only ../../win/storage/obans/storport/obans_mode.c 2>/dev/null
	@$(CC) $(CFLAGS) -DNVME_NO_WRITE=1 -DOBANS_RELEASE=1 -c -o build/robj/obans_mode_ro.o ../../win/storage/obans/storport/obans_mode.c
	@! nm build/robj/obans_mode_ro.o | grep -q obans_profile
	@echo "obans release: the write groups pass with OBANS_RELEASE and no gate id; obans-profile=release only in the release object; NVME_NO_WRITE=1 still wins; the two profiles exclude each other"

# the driver holds no disk address: no window, ESP or partition constant, no include of the window config, in the core or the glue
nolba:
	@! grep -rn -E 'nvme_window_cfg|NVME_WINDOW_|NVME_WRITE_GATE' ../../win/storage/obans/core ../../win/storage/obans/storport || { echo "obans nolba: a compiled window or gate reference"; exit 1; }
	@! grep -n -i -E '0x[0-9a-f]{7,}' ../../win/storage/obans/core/obans_guard.c  || { echo "obans nolba: a long hex constant in the guard"; exit 1; }
	@echo "obans nolba: no window, ESP, gate or disk constant in the driver core and glue"
