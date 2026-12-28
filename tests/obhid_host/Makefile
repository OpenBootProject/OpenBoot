# Host tests of win/input/obhid/core and shared/obhid, the driver-independent core of the Windows HID driver. One binary per group:
# $(O)/test_obhid_<group> from test_obhid_<group>.c, the shared runner, the optional rig and the core.
# Everything is written under $(O) so parallel lanes call `make O=<own dir> ...` and never share objects.
CC := clang
O ?= build
H := ../dbg_host
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function \
	-fsanitize=undefined -fsanitize-trap=undefined -DDBG_HOST \
	-I../../win/input/obhid/core -I../../shared/obhid -I../../openboot/src -I../../include -I$(H) -Ifixtures -I.

GROUPS := $(patsubst test_obhid_%.c,%,$(wildcard test_obhid_*.c))
CORE := $(wildcard ../../win/input/obhid/core/*.c)
SUPPORT := test_main.c $(wildcard obhid_rig.c)

EXTRA_frame := ../../openboot/src/ui_mtp_core.c
EXTRA_mbox := ../../openboot/src/ui_mtp_core.c
CFLAGS_inject := -DOBHID_TEST_INPUT -Wl,--wrap=obhid_core_route_inj   # C9: the test sees each synthesized frame
EXTRA_e2e := ../../openboot/src/dbg/dbg_obhid_inj.c   # C11: the EL2 writer and touch grammar, linked as is
CFLAGS_e2e := -DOBHID_TEST_INPUT

.PHONY: test pure fixtures-check
test: $(addprefix $(O)/test_obhid_,$(GROUPS))
	@set -e; for g in $(GROUPS); do $(O)/test_obhid_$$g; done
	@$(MAKE) --no-print-directory pure
	@bash check_doc.sh
	@bash check_hwrun_cmd.sh
	@echo "obhid_host: ALL PASS"

.SECONDEXPANSION:
$(O)/test_obhid_%: test_obhid_%.c $(SUPPORT) $(CORE) $$(EXTRA_$$*)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(CFLAGS_$*) -o $@ $(filter %.c,$^)

# the core references nothing but memcpy, memset and memcmp, and keeps no writable data (vacuous while CORE is empty)
pure:
	@mkdir -p $(O)/pure
	@if [ -n "$(CORE)" ]; then \
		for f in $(CORE); do clang -std=gnu11 -O1 -Wall -Werror -I../../win/input/obhid/core -I../../shared/obhid -I../../include -c -o $(O)/pure/$$(basename $$f .c).o $$f; done; \
		ld -r -o $(O)/pure/all.o $$(ls $(O)/pure/obhid_*.o); \
		bad=$$(nm -u $(O)/pure/all.o | awk 'NF==2 && $$2 !~ /^(memcpy|memset|memcmp)$$/ {print $$2}'); \
		test -z "$$bad" || { echo "obhid pure: undefined $$bad"; exit 1; }; \
		! nm $(O)/pure/all.o | grep -E ' [DdBb] '; fi
	@echo "obhid pure: only memcpy/memset/memcmp referenced, no writable data"

fixtures-check:
	@mkdir -p $(O)
	python3 -I fixtures/gen_fixtures.py fixtures/inputB1-r2-read.txt $(O)/fixtures.h
	cmp $(O)/fixtures.h fixtures/fixtures.h
	@echo "obhid fixtures: fixtures.h matches the generator"
