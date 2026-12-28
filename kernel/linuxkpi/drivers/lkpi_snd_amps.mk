# lkpi_snd_amps.kur: amplificadores de altavoz por I2C/SPI de los portatiles modernos (Cirrus
# CS35L41, CS35L54/56/57 y TI TAS2781/2563), que el codec Realtek de lkpi_snd_hda.kur gobierna por
# el "component framework". Solo se carga si el DSDT/SSDT declara uno (lkpi_boot.c).
# Lleva dentro lo que necesitan y el resto del kernel no usa: regmap completo, cs_dsp (DSP Halo),
# I2C DesignWare y SPI de Intel LPSS y AMD, y los GPIO de reset e identificacion.
LKPI_AMPS := kernel/linuxkpi/drivers/lkpi_snd_amps
LKPI_DRV_SRCDIR := $(LKPI_LINUX)
LKPI_AMP_DRV := cs35l41_hda_i2c cs35l41_hda_spi cs35l56_hda_i2c cs35l56_hda_spi tas2781_hda_i2c tas2781_hda_spi
LKPI_DRV_SRCS := $(addprefix drivers/base/regmap/,regmap.c regcache.c regcache-rbtree.c regcache-flat.c \
                   regmap-i2c.c regmap-spi.c) \
                 drivers/firmware/cirrus/cs_dsp.c lib/crc/crc8.c \
                 drivers/i2c/busses/i2c-designware-common.c drivers/i2c/busses/i2c-designware-master.c \
                 $(addprefix sound/soc/codecs/,cs35l41-lib.c cs35l56-shared.c cs-amp-lib.c \
                   tas2781-comlib.c tas2781-comlib-i2c.c tas2781-fmwlib.c) \
                 $(addprefix sound/hda/codecs/side-codecs/,cirrus_scodec.c cs35l41_hda.c \
                   cs35l41_hda_property.c cs35l56_hda.c tas2781_hda.c $(addsuffix .c,$(LKPI_AMP_DRV)))
LKPI_DRV_LOCAL_SRCS := $(addprefix $(LKPI_AMPS)/,amps_gpio.c amps_pins_intel.c amps_spi.c amps_spi_amd.c \
                         amps_lpss.c amps_bus.c amps_fake.c amps_compat.c)
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
$(eval $(call LKPI_SND_MULTIINIT,lkpi_snd_amps,$(LKPI_AMP_DRV) amps_bus))
# las cabeceras propias, antes que las de LinuxKPI
LKPI_CFLAGS := -I$(LKPI_AMPS)/inc $(LKPI_CFLAGS)
LKPI_DRV_CFLAGS := $(LKPI_SND_CFLAGS) -idirafter $(LKPI_LINUX)/include -include $(LKPI_AMPS)/amps_prelude.h -I$(LKPI_AMPS) \
                   -I$(LKPI_LINUX)/sound/hda/common -I$(LKPI_LINUX)/drivers/i2c/busses -I$(LKPI_LINUX)/drivers/pinctrl/intel -I$(LKPI_LINUX)/drivers/spi -I$(LKPI_LINUX)/drivers/mfd \
                   -fshort-wchar -DCONFIG_REGMAP=1 -DCONFIG_REGMAP_I2C=1 -DCONFIG_REGMAP_SPI=1 -DCONFIG_I2C=1 -DCONFIG_SPI=1 \
                   -DCONFIG_SPI_MASTER=1 -DCONFIG_ACPI=1 -DCONFIG_FW_CS_DSP=1 -DCONFIG_CRC8=1
# sin maple tree en LinuxKPI: la cache de registros va en el arbol rojinegro, igual de valido
LKPI_DRV_SEDEXPR := s/REGCACHE_MAPLE/REGCACHE_RBTREE/;/&regcache_maple_ops,/d;/adap->bus_recovery_info = rinfo;/d;/^postcore_initcall(regmap_initcall);/d
LKPI_DRV_INSTALL := linuxkpi
