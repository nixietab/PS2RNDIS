EE_BIN = usbdump.elf
EE_OBJS = main.o usbd_irx.o usbdump_irx.o \
          ping.o netman_irx.o usbrndis_irx.o
# Each *_irx.c is an IOP module converted to a C array and linked into the ELF.
EE_LIBS = -lpad -lnetman lib/libps2ip.a -ldebug -lpatches

all: $(EE_BIN)

$(EE_BIN): lib/libps2ip.a

lib/libps2ip.a:
	bash ../../tools/build-ps2ip.sh

usbd_irx.c: $(PS2SDK)/iop/irx/usbd_mini.irx
	$(PS2SDK)/bin/bin2c $< $@ usbd_irx

netman_irx.c: $(PS2SDK)/iop/irx/netman.irx
	$(PS2SDK)/bin/bin2c $< $@ netman_irx

# usbdump_irx.c is checked in

usbrndis_irx.c: ../rndis/usbrndis.irx
	$(PS2SDK)/bin/bin2c $< $@ usbrndis_irx

../rndis/usbrndis.irx: ../rndis/usbrndis.c ../common.h
	$(MAKE) -C ../rndis

clean:
	rm -f $(EE_BIN) $(EE_OBJS) usbd_irx.c netman_irx.c usbrndis_irx.c lib/libps2ip.a
	$(MAKE) -C ../rndis clean

include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.eeglobal
