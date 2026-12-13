# Test of the cheshire_v2 board, built with the riscv64 GCC of RISCV_GCC
BUILDDIR ?= build
ELF = $(BUILDDIR)/test
CC = $(RISCV_GCC)/bin/riscv64-unknown-elf-gcc
CFLAGS = -march=rv64imafdc -mabi=lp64d -mcmodel=medany -O2 -g -ffreestanding -fno-builtin \
	-nostdlib -nostartfiles -static -T link.ld -Wl,--no-warn-rwx-segments

all: run

$(ELF): crt0.S test.c link.ld
	mkdir -p $(BUILDDIR)
	$(CC) $(CFLAGS) crt0.S test.c -o $@

build: $(ELF)

run: $(ELF)
	gvrun --target cheshire_v2 --work-dir $(BUILDDIR) --param soc/binary=$(abspath $(ELF)) run $(runner_args)

clean:
	rm -rf $(BUILDDIR)

.PHONY: all build run clean
