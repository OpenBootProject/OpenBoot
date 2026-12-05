# Host tests of win/usb/obusbc/core, the KMDF-independent dwc3 and ATC glue of the Windows driver. One binary per group: build/test_obusbc_<group>
# from test_obusbc_<group>.c, the shared runner (the dbg_host one), the rig and the core.
CC := clang
OB := ../../win/usb/obusbc/core
H := ../dbg_host
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
	-fsanitize=undefined -fsanitize-trap=undefined -DDBG_HOST -I$(OB) -I../../openboot/src -I../../include -I$(H) -I.

GROUPS := seq safety
CORE := $(wildcard $(OB)/*.c)

.PHONY: test
test: $(addprefix build/test_obusbc_,$(GROUPS))
	@set -e; for g in $(GROUPS); do build/test_obusbc_$$g; done
	@bash ./check_obusbc_pure.sh
	@echo "obusbc_host: ALL PASS"

build/test_obusbc_%: test_obusbc_%.c test_main.c obusbc_rig.c $(CORE) $(wildcard $(OB)/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
