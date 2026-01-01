CLANG ?= clang
LLD_LINK ?= lld-link

CFLAGS := --target=aarch64-unknown-windows -std=c11 -O2 -Wall -Wextra -Werror \
	-ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar \
	-fno-asynchronous-unwind-tables -fno-unwind-tables -mgeneral-regs-only \
	-Iinclude
LDFLAGS := /machine:arm64 /subsystem:efi_application /entry:efi_main \
	/nodefaultlib /noimplib

.PHONY: all test clean
all: build/hello.efi

build:
	mkdir -p $@

build/hello.o: hello.c include/efi.h Makefile | build
	$(CLANG) $(CFLAGS) -c $< -o $@

build/hello.efi: build/hello.o Makefile
	$(LLD_LINK) $(LDFLAGS) /out:$@ $<

test: all
	python3 tests/test_hello_pe.py

clean:
	rm -rf build
