# SPDX-License-Identifier: GPL-2.0
#
# Out-of-tree build of a patched nvme-core + nvme (PCI) for the Apple T2 ANS2
# inline-AES crypto read. The source files are the kernel's own
# drivers/nvme/host/* (staged by package.nix from kernel.src and patched); this
# Kbuild mirrors the in-tree drivers/nvme/host/Makefile, trimmed to the two
# modules we ship (nvme-core, nvme). The CONFIG_-gated objects resolve from the
# kernel's autoconf during the out-of-tree build, so this tracks whatever the
# booted kernel enabled.
#
# ccflags -I$(src) lets trace.h (TRACE_INCLUDE_PATH .) resolve out-of-tree.
ccflags-y += -I$(src)

obj-m += nvme-core.o
obj-m += nvme.o

nvme-core-y				+= core.o ioctl.o sysfs.o pr.o
nvme-core-$(CONFIG_NVME_VERBOSE_ERRORS)	+= constants.o
nvme-core-$(CONFIG_TRACING)		+= trace.o
nvme-core-$(CONFIG_NVME_MULTIPATH)	+= multipath.o
nvme-core-$(CONFIG_BLK_DEV_ZONED)	+= zns.o
nvme-core-$(CONFIG_FAULT_INJECTION_DEBUG_FS)	+= fault_inject.o
nvme-core-$(CONFIG_NVME_HWMON)		+= hwmon.o
nvme-core-$(CONFIG_NVME_HOST_AUTH)	+= auth.o

nvme-y					+= pci.o

KDIR ?= /lib/modules/$(shell uname -r)/build
KVER ?= $(shell uname -r)
PWD  := $(shell pwd)
# updates/ (not misc/): depmod ranks updates/ above kernel/, so this nvme.ko /
# nvme-core.ko override the in-tree ones in both modprobe and the initrd.
MODDEST ?= /lib/modules/$(KVER)/updates

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	find $(PWD) -type f \( -name '*.o' -o -name '*.ko' -o -name '*.mod' \
		-o -name '*.mod.c' -o -name '.*.cmd' -o -name 'Module.symvers' \
		-o -name 'modules.order' \) -delete

install: all
	install -d -o root -g root -m 0755 $(MODDEST)
	install -o root -g root -m 0644 nvme-core.ko nvme.ko $(MODDEST)/
	depmod -a $(KVER)

.PHONY: all clean install
