# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Out-of-tree build against JetPack 6 (L4T r36) or JetPack 7 (L4T r39).
# Needs the packages nvidia-l4t-kernel-headers and
# nvidia-l4t-kernel-oot-headers.

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build

# tegracam headers and symbols: nvidia-public on JetPack 7, nvidia-oot on 6
NVSRC ?= $(firstword $(wildcard /usr/src/nvidia/nvidia-public \
				/usr/src/nvidia/nvidia-oot))

obj-m := imx500.o

# compat/ supplies <nvidia/conftest.h>
ccflags-y += -I$(NVSRC)/include -I$(src)/compat

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) \
		KBUILD_EXTRA_SYMBOLS="$(NVSRC)/Module.symvers" modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install: all
	mkdir -p /lib/modules/$(KVER)/updates
	cp imx500.ko /lib/modules/$(KVER)/updates/
	depmod -a $(KVER)
