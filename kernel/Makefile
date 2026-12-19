NAME           := kernel
SRCS           := framework/main.c $(shell find -L ./src/ -name "*.c")
INC_PATH       := include/ framework/

# GCC 13 reports a false -Warray-bounds in am/src/x86/qemu/ioe.c (MMIO at 0x0).
# Must be exported so the am/klib sub-makes inherit it too (same as L0).
export CFLAGS += -Wno-array-bounds

# $(CURDIR) instead of $(PWD) so that `make -C kernel` from the repo root works.
export AM_HOME := $(CURDIR)/../abstract-machine
ifeq ($(ARCH),)
export ARCH    := x86_64-qemu
endif

include $(AM_HOME)/Makefile
# This AM enumerates CPUs via the legacy MP table (one entry per QEMU socket).
QEMU_FLAGS := $(subst cores=$(smp),cores=1,$(subst sockets=1,sockets=$(smp),$(QEMU_FLAGS)))
include ../oslabs.mk

# 本地调试/自测开关：make -C kernel DEBUG_LOCAL=1 [SELFTEST_STEP=4..9] [STEP9_DEPTH=1..5] ...
# 默认不定义，保证 OJ/最终镜像不编入自测代码与调试日志。
# 切换 DEBUG_LOCAL 或 SELFTEST_STEP 后请先 make -C kernel clean，避免旧 .o 复用。
SELFTEST_STEP ?= 10
STEP9_DEPTH ?= 4
ifeq ($(DEBUG_LOCAL),1)
CFLAGS += -DDEBUG_LOCAL -DSELFTEST_STEP=$(SELFTEST_STEP) -DSTEP9_DEPTH=$(STEP9_DEPTH)
endif

image: git

# `make run` opens a GTK window; this variant keeps everything on stdio so it
# works over SSH. Serial output is multiplexed with the QEMU monitor.
.PHONY: run-nographic
run-nographic: image
	@timeout $${RUN_SECS:-10} qemu-system-x86_64 $(QEMU_FLAGS) -display none || true

# ---------------------------------------------------------------------------
# Host (Linux) regression tests for the physical memory allocator.
#
# They link only src/pmm.c and provide their own stubs for the AM entry points
# (heap, putch, cpu_current, iset), so they keep working while the kernel side
# grows traps, threads and devices. Add new .c files that kalloc needs to
# PMM_SRCS.
# ---------------------------------------------------------------------------
PMM_SRCS  := src/pmm.c
HOSTCC    ?= cc
HOSTFLAGS := -std=gnu11 -O2 -g -Wall -Werror -pthread $(HOSTCFLAGS) \
             -Wno-error=array-bounds -DARCH_H='"arch/x86_64-qemu.h"' $(INCFLAGS)

.PHONY: test bench heap4g
test: build/test-pmm
	./build/test-pmm

bench: build/bench-pmm
	./build/bench-pmm 1
	./build/bench-pmm 2
	./build/bench-pmm 4

heap4g: build/heap4g-pmm
	./build/heap4g-pmm

build/test-pmm: $(PMM_SRCS) test/pmm.c
	@mkdir -p build
	$(HOSTCC) $(HOSTFLAGS) $(PMM_SRCS) test/pmm.c -o $@

build/bench-pmm: $(PMM_SRCS) test/bench.c
	@mkdir -p build
	$(HOSTCC) $(HOSTFLAGS) $(PMM_SRCS) test/bench.c -o $@

build/heap4g-pmm: $(PMM_SRCS) test/heap4g.c
	@mkdir -p build
	$(HOSTCC) $(HOSTFLAGS) $(PMM_SRCS) test/heap4g.c -o $@
