NAME           := kernel
ENTRY          := framework/main.c
ifeq ($(PMM_STRESS),1)
NAME           := pmm-stress
ENTRY          := test/qemu.c
endif
KERNEL_SRCS    := $(shell find -L ./src/ -name "*.c")
SRCS           := $(ENTRY) $(KERNEL_SRCS)
INC_PATH       := include/ framework/

export AM_HOME := $(CURDIR)/../abstract-machine
ifeq ($(ARCH),)
export ARCH    := x86_64-qemu
endif

ifneq ($(filter %-qemu,$(ARCH)),)
# L1 only uses TRM/MPE. Drop the unused AM drivers and their video buffers.
am: export CFLAGS := $(CFLAGS) -ffunction-sections -fdata-sections -Wno-error=array-bounds
LDFLAGS += --gc-sections
endif

include $(AM_HOME)/Makefile
# This AM enumerates CPUs via the legacy MP table (one entry per QEMU socket).
QEMU_FLAGS := $(subst cores=$(smp),cores=1,$(subst sockets=1,sockets=$(smp),$(QEMU_FLAGS)))
include ../oslabs.mk
image: git

HOSTCC    ?= cc
HOSTFLAGS := -std=gnu11 -O2 -g -Wall -Werror -pthread $(HOSTCFLAGS) \
             -DARCH_H='"arch/x86_64-qemu.h"' $(INCFLAGS)

.PHONY: test bench heap4g
test: build/test-pmm
	./build/test-pmm

bench: build/bench-pmm
	./build/bench-pmm 1
	./build/bench-pmm 2
	./build/bench-pmm 4

heap4g: build/heap4g-pmm
	./build/heap4g-pmm

build/test-pmm: $(KERNEL_SRCS) test/pmm.c
	@mkdir -p build
	$(HOSTCC) $(HOSTFLAGS) $(KERNEL_SRCS) test/pmm.c -o $@

build/bench-pmm: $(KERNEL_SRCS) test/bench.c
	@mkdir -p build
	$(HOSTCC) $(HOSTFLAGS) $(KERNEL_SRCS) test/bench.c -o $@

build/heap4g-pmm: $(KERNEL_SRCS) test/heap4g.c
	@mkdir -p build
	$(HOSTCC) $(HOSTFLAGS) $(KERNEL_SRCS) test/heap4g.c -o $@
