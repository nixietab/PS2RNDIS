BUILD_DIR := build

IOP_DIR   := src/iop
RNDIS_DIR := src/rndis
EE_DIR    := src/ee

IOP_IRX   := usbdump.irx
RNDIS_IRX := usbrndis.irx
EE_ELF    := usbdump.elf

.PHONY: all clean

all: | $(BUILD_DIR)
	@echo "==> Building IOP: $(IOP_IRX)"
	$(MAKE) -C $(IOP_DIR)
	@echo "==> Building IOP: $(RNDIS_IRX)"
	$(MAKE) -C $(RNDIS_DIR)
	@echo "==> Building EE: $(EE_ELF)"
	$(MAKE) -C $(EE_DIR)
	@echo "==> Copying artifacts to $(BUILD_DIR)/"
	cp -f $(IOP_DIR)/$(IOP_IRX) $(BUILD_DIR)/
	cp -f $(RNDIS_DIR)/$(RNDIS_IRX) $(BUILD_DIR)/
	cp -f $(EE_DIR)/$(EE_ELF) $(BUILD_DIR)/
	@echo "==> Done"
	@ls -lh $(BUILD_DIR)/$(IOP_IRX) $(BUILD_DIR)/$(RNDIS_IRX) $(BUILD_DIR)/$(EE_ELF)

$(BUILD_DIR):
	mkdir -p $@

clean:
	-$(MAKE) -C $(EE_DIR) clean
	-$(MAKE) -C $(IOP_DIR) clean
	-$(MAKE) -C $(RNDIS_DIR) clean
	rm -rf $(BUILD_DIR)
	@echo "==> Clean"
