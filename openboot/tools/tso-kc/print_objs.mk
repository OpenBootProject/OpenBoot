# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Helper included AFTER the main Makefile (make -f Makefile -f this print-*)
# to extract the exact build variables without editing the Makefile.
# All KC-only build logic lives in tools/tso-kc/.
.PHONY: print-objs print-tools
print-objs:
	@echo $(BUILD_ALL_OBJS)
print-tools:
	@echo "CC='$(CC)'"
	@echo "LD='$(LD)'"
	@echo "OBJCOPY='$(OBJCOPY)'"
	@echo "LDFLAGS='$(LDFLAGS)'"
	@echo "CFLAGS='$(CFLAGS)'"
