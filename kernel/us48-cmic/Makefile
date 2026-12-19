# us48_cmic.ko = driver core + the shared bcm-cmic core (common/bcm-cmic), copied next to the driver at build.
# us48_cmic_xe.ko only uses the exported us48_* symbols (TSC loader + HiGig in the core, both units) and us48_pci (aux parent).
BCM := $(src)/../../common/bcm-cmic
BCM_FILES := bcm_cmic_schan.c bcm_cmic_miim.c bcm_cmic_hr2.c bcm_cmic_hr2_init.c bcm_hr2_sdk_init.c bcm_cmic.h

obj-m := us48_cmic.o us48_cmic_xe.o
us48_cmic-y := us48_cmic_core.o us48_cmic_sw.o us48_cmic_pwr.o us48_cmic_mdio.o us48_cmic_phy.o us48_cmic_phylink.o us48_cmic_sfp.o us48_cmic_led.o us48_cmic_zc.o us48_cmic_fp.o us48_cmic_stats.o us48_cmic_learn.o us48_cmic_lpbk.o us48_cmic_storm.o us48_cmic_cpuq.o us48_cmic_prof.o us48_cmic_ser_tcam.o us48_cmic_ser.o us48_cmic_err.o us48_cmic_linkscan.o us48_tsc_fw.o bcm_cmic_schan.o bcm_cmic_miim.o bcm_cmic_hr2.o bcm_cmic_hr2_init.o bcm_hr2_sdk_init.o
us48_cmic_xe-y := us48_cmic_xe_main.o
# -I$(BCM): the generated init data headers are included from common/, not copied
# bcm-phy-lib.h: private header of the in-tree Broadcom PHY library (its symbols are exported)
ccflags-y += -I$(src) -I$(src)/../us48-pci -I$(src)/../../hwdb/gen -I$(BCM) -I$(srctree)/drivers/net/phy

$(addprefix $(obj)/,$(BCM_FILES)): $(obj)/%: $(BCM)/%
	$(Q)cp $< $@
$(addprefix $(obj)/,us48_cmic_core.o us48_cmic_sw.o us48_cmic_pwr.o us48_cmic_mdio.o us48_cmic_phy.o us48_cmic_phylink.o us48_cmic_sfp.o us48_cmic_led.o us48_cmic_zc.o us48_cmic_fp.o us48_cmic_stats.o us48_cmic_learn.o us48_cmic_lpbk.o us48_cmic_storm.o us48_cmic_cpuq.o us48_cmic_ser_tcam.o us48_cmic_ser.o us48_cmic_err.o us48_cmic_linkscan.o bcm_cmic_schan.o bcm_cmic_miim.o bcm_cmic_hr2.o bcm_cmic_hr2_init.o bcm_hr2_sdk_init.o): $(obj)/bcm_cmic.h
