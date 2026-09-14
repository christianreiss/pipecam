# Out-of-tree build for the pipecam V4L2 driver.
#
# pipecam.c is identical to the upstream submission; pipecam-compat.h supplies
# the current mainline API on the older kernels this package still supports.
obj-m += pipecam.o
ccflags-y += -include $(src)/pipecam-compat.h

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
PWD  := $(CURDIR)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

install: all
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install

.PHONY: all clean install
