# Out-of-tree build of ideapad_pro5_14aph8 against the running kernel (or KVER=...).
#
#   make                build ideapad_pro5_14aph8.ko
#   make sign           sign it with SIGN_KEY / SIGN_CERT (see README, Secure Boot)
#   sudo make install   copy to /lib/modules/$(KVER)/extra and run depmod
#   make clean

obj-m := ideapad_pro5_14aph8.o

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
SIGN_KEY  ?= signing_key.pem
SIGN_CERT ?= signing_key.x509

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

sign: all
	$(KDIR)/scripts/sign-file sha512 $(SIGN_KEY) $(SIGN_CERT) ideapad_pro5_14aph8.ko

install: all
	install -D -m 0644 ideapad_pro5_14aph8.ko /lib/modules/$(KVER)/extra/ideapad_pro5_14aph8.ko
	depmod -a $(KVER)

.PHONY: all clean sign install
