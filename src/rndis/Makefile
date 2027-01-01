# Builds usbrndis.irx, the RNDIS host driver.
IOP_BIN = usbrndis.irx
IOP_OBJS = usbrndis.o imports.o

all: $(IOP_BIN)
clean:
	rm -rf $(IOP_BIN) obj *.elf

include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.iopglobal
