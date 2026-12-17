# Out-of-tree build of the dhara kernel module.
#   make                 # build against the running kernel
#   make KDIR=/path/to/linux-headers-X
#   make clean
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all clean
