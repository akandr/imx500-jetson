# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Out-of-tree build against JetPack 6 (L4T r36) or JetPack 7 (L4T r39).
# Needs the packages nvidia-l4t-kernel-headers and
# nvidia-l4t-kernel-oot-headers. On L4T r32 (Jetson Nano, kernel 4.9) the
# first package holds the kernel and the tegracam headers.

KVER ?= $(shell uname -r)

# tegracam headers and symbols: nvidia-public on JetPack 7, nvidia-oot on 6
NVSRC ?= $(firstword $(wildcard /usr/src/nvidia/nvidia-public \
				/usr/src/nvidia/nvidia-oot))

# L4T r32: one header package holds the kernel and the tegracam headers
ifeq ($(NVSRC),)
  HDRS ?= $(firstword $(wildcard /usr/src/linux-headers-$(KVER)-ubuntu*_aarch64))
  KDIR ?= $(firstword $(wildcard $(HDRS)/kernel-*))
  NVSRC := $(HDRS)/nvidia
endif
KDIR ?= /lib/modules/$(KVER)/build

obj-m := imx500.o

# compat/ supplies <nvidia/conftest.h>
ccflags-y += -I$(NVSRC)/include -I$(src)/compat

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) \
		KBUILD_EXTRA_SYMBOLS="$(wildcard $(NVSRC)/Module.symvers)" modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install: all
	mkdir -p /lib/modules/$(KVER)/updates
	cp imx500.ko /lib/modules/$(KVER)/updates/
	depmod -a $(KVER)
