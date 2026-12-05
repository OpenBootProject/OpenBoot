# Host tests of win/network/obbt-n1/core, the KMDF-independent ACIPC and HCI part of the N1 Bluetooth transport. One binary per group:
# build/test_obbt_<group> from test_obbt_<group>.c, the shared runner (the dbg_host one) and the core.
CC := clang
OB := ../../win/network/obbt-n1/core
H := ../dbg_host
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
	-fsanitize=undefined -fsanitize-trap=undefined -DDBG_HOST -I$(OB) -I../../openboot/src -I../../include -I$(H) -I.

GROUPS := acipc hci dsd audio sco
CORE := $(wildcard $(OB)/*.c)

.PHONY: test
test: $(addprefix build/test_obbt_,$(GROUPS))
	@set -e; for g in $(GROUPS); do build/test_obbt_$$g; done
	@bash ./check_obbt_pure.sh
	@echo "obbt_host: ALL PASS"

build/test_obbt_%: test_obbt_%.c test_main.c $(CORE) $(wildcard $(OB)/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
