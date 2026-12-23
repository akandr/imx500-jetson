# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Out-of-tree build against JetPack 7 (L4T r39). Needs the packages
# nvidia-l4t-kernel-headers and nvidia-l4t-kernel-oot-headers.

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
NVPUB ?= /usr/src/nvidia/nvidia-public

obj-m := imx500.o

# compat/ supplies <nvidia/conftest.h>
ccflags-y += -I$(NVPUB)/include -I$(src)/compat

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) \
		KBUILD_EXTRA_SYMBOLS="$(NVPUB)/Module.symvers" modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install: all
	mkdir -p /lib/modules/$(KVER)/updates
	cp imx500.ko /lib/modules/$(KVER)/updates/
	depmod -a $(KVER)
