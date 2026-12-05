# Out-of-tree build of aph8_fan against the running kernel (or KVER=...).
#
#   make                build aph8_fan.ko
#   make sign           sign it with SIGN_KEY / SIGN_CERT (see README, Secure Boot)
#   sudo make install   copy to /lib/modules/$(KVER)/extra and run depmod
#   make clean

obj-m := aph8_fan.o

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
SIGN_KEY  ?= signing_key.pem
SIGN_CERT ?= signing_key.x509

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

sign: all
	$(KDIR)/scripts/sign-file sha512 $(SIGN_KEY) $(SIGN_CERT) aph8_fan.ko

install: all
	install -D -m 0644 aph8_fan.ko /lib/modules/$(KVER)/extra/aph8_fan.ko
	depmod -a $(KVER)

.PHONY: all clean sign install
