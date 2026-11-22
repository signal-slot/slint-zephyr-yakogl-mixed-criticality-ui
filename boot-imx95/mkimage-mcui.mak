# SPDX-License-Identifier: Apache-2.0
#
# imx-mkimage's iMX95/soc.mak plus the container of the fastest start
# (boot-imx95/build.sh copies this file next to soc.mak):
#
#   flash_mcui_direct: as flash_m7_ddr (ELE firmware, OEI with the DRAM
#   training, SM, the M7 at 0x80000000), plus TF-A as the A55's executable
#   image and the Supervisor as a load-only image at 0xD0000000, all in the
#   first container the boot ROM loads. The System Manager starts the A55
#   at the first executable image the ROM lists for it (its
#   DEV_SM_RomBootCpuGet), TF-A; TF-A, built with
#   PLAT_NS_IMAGE_OFFSET=0xD0000000, enters the Supervisor as BL33. No SPL,
#   no second container, no U-Boot.
include soc.mak

SUPERVISOR_IMG ?= supervisor.bin
SUPERVISOR_ADDR ?= 0xd0000000

flash_mcui_direct: $(MKIMG) $(AHAB_IMG) $(MCU_IMG) $(M7_IMG) bl31.bin $(SUPERVISOR_IMG) $(OEI_IMG_M33)
	./$(MKIMG) -soc IMX9 -cntr_version $(CTNR_VERSION) $(MMC_FAST_HASH) \
		   -append $(AHAB_IMG) -c $(OEI_OPT_M33) -msel $(MSEL) \
		   -m33 $(MCU_IMG) 0 $(MCU_TCM_ADDR) \
		   -m7 $(M7_IMG) 0 $(M7_DDR_ADDR) $(M7_DDR_ADDR) \
		   -ap bl31.bin a55 $(ATF_LOAD_ADDR) \
		   -data $(SUPERVISOR_IMG) a55 $(SUPERVISOR_ADDR) $(V2X_DUMMY) -out flash.bin
