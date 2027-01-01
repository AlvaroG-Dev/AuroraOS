# LinuxKPI: la capa (build/linuxkpi/linuxkpi.kur) y sus .kur de prueba.
# Lo incluye el Makefile principal. Plan_LinuxKPI.md (L0.4, L0.5, L1).
include kernel/linuxkpi/flags.mk
include kernel/linuxkpi/linux-version.mk

LKPI_BUILD   := build/linuxkpi
LKPI_SRCS    := $(wildcard kernel/linuxkpi/*.c kernel/linuxkpi/kernel/*.c kernel/linuxkpi/lib/*.c \
                           kernel/linuxkpi/mm/*.c kernel/linuxkpi/base/*.c kernel/linuxkpi/pci/*.c \
                           kernel/linuxkpi/fs/*.c kernel/linuxkpi/dma/*.c kernel/linuxkpi/misc/*.c \
                           kernel/linuxkpi/net/*.c)
LKPI_SRCS    := $(filter-out kernel/linuxkpi/kur_manifest.c,$(LKPI_SRCS))
LKPI_OBJS    := $(patsubst kernel/linuxkpi/%.c,$(LKPI_BUILD)/obj/%.o,$(LKPI_SRCS))

# Codigo de Linux que la capa compila tal cual (fences y dma_resv, K7), desde
# el arbol fijado (scripts/fetch-linux-drivers.sh; no se versiona). Los
# simbolos se renombran con prefijo lkpi_ en las cabeceras. Un parche minimo
# versionado en kernel/linuxkpi/patches/<fichero>.patch se aplica a una copia
# en build/ (el arbol descargado no se toca).
LKPI_LINUX      ?= build/linuxkpi_src/linux
LKPI_EXT_SRCS   := drivers/dma-buf/dma-fence.c drivers/dma-buf/dma-fence-array.c \
                   drivers/dma-buf/dma-fence-chain.c drivers/dma-buf/dma-fence-unwrap.c \
                   drivers/dma-buf/dma-resv.c drivers/dma-buf/sync_file.c
LKPI_EXT_OBJS   := $(patsubst %.c,$(LKPI_BUILD)/obj/ext/%.o,$(LKPI_EXT_SRCS))
LKPI_OBJS       += $(LKPI_EXT_OBJS)
.SECONDARY: $(patsubst %.c,$(LKPI_BUILD)/ext-src/%.c,$(LKPI_EXT_SRCS))

# Con parche: copia + patch; sin parche: el fichero del arbol.
$(LKPI_BUILD)/ext-src/%.c: $(LKPI_LINUX)/%.c
	@test -f $< || { echo "falta $< : ejecuta scripts/fetch-linux-drivers.sh"; exit 1; }
	@mkdir -p $(dir $@)
	@cp $< $@
	@if [ -f kernel/linuxkpi/patches/$(notdir $<).patch ]; then \
		echo "[LKPI-PATCH] $(notdir $<)"; \
		patch -s $@ kernel/linuxkpi/patches/$(notdir $<).patch || exit 1; fi

$(LKPI_BUILD)/obj/ext/%.o: $(LKPI_BUILD)/ext-src/%.c $(LKPI_HDRS) kernel/linuxkpi/flags.mk $(wildcard kernel/linuxkpi/patches/*.patch)
	@mkdir -p $(dir $@)
	@echo "[LKPI-CC] $(patsubst $(LKPI_BUILD)/ext-src/%,%,$<) (Linux)"
	@$(LKPI_CC) $(LKPI_CFLAGS) -DKBUILD_MODNAME='"linuxkpi"' -I$(dir $(LKPI_LINUX)/$*.c) -c $< -o $@
LKPI_HDRS    := $(shell find include/linuxkpi kernel/linuxkpi -name '*.h' 2>/dev/null)
LKPI_TESTS   := $(patsubst tests/linuxkpi/%/drv.mk,%,$(wildcard tests/linuxkpi/*/drv.mk))
LKPI_MODDIR  := sysroot/lib/modules/linuxkpi

$(LKPI_BUILD)/obj/%.o: kernel/linuxkpi/%.c $(LKPI_HDRS) kernel/linuxkpi/flags.mk
	@mkdir -p $(dir $@)
	@echo "[LKPI-CC] $<"
	@$(LKPI_CC) $(LKPI_CFLAGS) -DKBUILD_MODNAME='"linuxkpi"' -c $< -o $@

$(LKPI_BUILD)/linuxkpi.o: $(LKPI_OBJS)
	@$(LKPI_LD) -r -o $@ $^

$(LKPI_BUILD)/linuxkpi.kur: $(LKPI_BUILD)/linuxkpi.o tools/kurbuild
	@echo "[KURBUILD] linuxkpi"
	@./tools/kurbuild -H $< $@

.PHONY: linuxkpi linuxkpi-tests linuxkpi-drv linuxkpi-clean linuxkpi-firmware
# SELFHOST=1 (compilando dentro de AuroraOS): no hay arbol de Linux ni
# linux-firmware, asi que se reutilizan los .kur y el firmware ya instalados en
# el sistema en ejecucion (LKPI_PREBUILT, por defecto /lib/modules/linuxkpi).
LKPI_PREBUILT ?= /lib/modules/linuxkpi
LKPI_PREBUILT_FW ?= /lib/firmware
.PHONY: linuxkpi-prebuilt linuxkpi-build
linuxkpi: $(if $(filter 1,$(SELFHOST)),linuxkpi-prebuilt,linuxkpi-build)
linuxkpi-prebuilt:
	@test -f $(LKPI_PREBUILT)/linuxkpi.kur || { echo "[LKPI] SELFHOST: falta $(LKPI_PREBUILT)/linuxkpi.kur"; exit 1; }
	@echo "[LKPI] SELFHOST: reutilizando .kur de $(LKPI_PREBUILT)"
	@mkdir -p $(LKPI_MODDIR) sysroot/lib/firmware
	@cp -af $(LKPI_PREBUILT)/. $(LKPI_MODDIR)/
	@if [ -d $(LKPI_PREBUILT_FW) ]; then cp -a $(LKPI_PREBUILT_FW)/. sysroot/lib/firmware/; fi

linuxkpi-build: $(LKPI_BUILD)/linuxkpi.kur linuxkpi-tests linuxkpi-modules linuxkpi-firmware
	@mkdir -p $(LKPI_MODDIR)
	@cp -f $(LKPI_BUILD)/linuxkpi.kur $(LKPI_MODDIR)/linuxkpi.kur

# Modulos de infraestructura de Linux sobre la capa (kernel/linuxkpi/drivers/<n>.mk):
# el nucleo virtio (L5) y, mas adelante, el de DRM. Se cargan bajo demanda.
LKPI_MODULES := lkpi_virtio lkpi_drm lkpi_ttm lkpi_drm_display lkpi_i915 lkpi_bochs lkpi_simpledrm lkpi_virtio_gpu lkpi_r8169 lkpi_e1000e lkpi_igc lkpi_cfg80211 lkpi_mac80211 lkpi_iwlwifi lkpi_iwlmvm lkpi_e1000 lkpi_igb lkpi_alx lkpi_tg3 lkpi_mii lkpi_atl1c lkpi_atl1e lkpi_sky2 lkpi_forcedeth lkpi_8139too lkpi_8139cp lkpi_via_rhine lkpi_via_velocity lkpi_pcnet32 lkpi_e100 lkpi_bnx2 lkpi_vmxnet3 lkpi_rtw88 lkpi_rtw88_8822b lkpi_rtw88_8822c lkpi_rtw88_8821c lkpi_rtw88_8723d lkpi_rtw89 lkpi_rtw89_8852a lkpi_rtw89_8852b lkpi_rtw89_8852bt lkpi_rtw89_8852c lkpi_rtw89_8851b lkpi_rtw89_8922a lkpi_mt76 lkpi_mt7921e lkpi_mt7925e lkpi_mt7915e lkpi_ath lkpi_ath9k lkpi_ath10k lkpi_usbcore lkpi_usbnet lkpi_cdc_ether lkpi_rndis_host lkpi_ax88179 lkpi_dm9601 lkpi_cdc_subset lkpi_r8152 lkpi_asix lkpi_smsc95xx lkpi_bt lkpi_btusb lkpi_btsim lkpi_virtio_net lkpi_wlansim lkpi_snd lkpi_snd_hda lkpi_snd_pci lkpi_snd_virtio lkpi_snd_usb lkpi_snd_amps lkpi_mei lkpi_mmc lkpi_rtsx_pci lkpi_rtsx_sdmmc lkpi_sdhci
.PHONY: linuxkpi-modules
linuxkpi-modules: tools/kurbuild
	@# Se comprueba un fichero de cada familia anadida con el tiempo (igb, atheros,
	@# bluetooth, USB, mt76, sonido, amplificadores): un arbol extraido por una version vieja del script
	@# tenia igb pero no atl1c ("No rule to make target atl1c_main.o").
	@for f in drivers/net/ethernet/intel/igb/igb_main.c \
		drivers/net/ethernet/atheros/atl1c/atl1c_main.c \
		drivers/net/ethernet/via/via-rhine.c drivers/net/vmxnet3/vmxnet3_drv.c \
		drivers/net/usb/r8152.c drivers/bluetooth/btusb.c \
		drivers/net/wireless/realtek/rtw89/core.c \
		drivers/net/wireless/mediatek/mt76/mt7915/main.c \
		sound/core/pcm_native.c sound/usb/card.c \
		drivers/firmware/cirrus/cs_dsp.c drivers/mmc/core/core.c drivers/misc/mei/main.c; do \
		[ -f $(LKPI_LINUX)/$$f ] || { \
			echo "[LKPI] falta $$f: las fuentes de Linux son de una version vieja del script; se vuelven a extraer"; \
			scripts/fetch-linux-drivers.sh --no-nvidia || exit 1; break; }; \
	done
	@for m in $(LKPI_MODULES); do \
		$(MAKE) --no-print-directory -f kernel/linuxkpi/drv.mk DRV=$$m \
			KUR_CC="$(KUR_CC)" install || exit 1; \
	done

# Ficheros de linux-firmware para el initrd (kernel/linuxkpi/firmware.list).
linuxkpi-firmware:
	@scripts/install-linux-firmware.sh sysroot

linuxkpi-tests: tools/kurbuild
	@for t in $(LKPI_TESTS); do \
		$(MAKE) --no-print-directory -f kernel/linuxkpi/drv.mk DRV=$$t \
			KUR_CC="$(KUR_CC)" install || exit 1; \
	done

# make linuxkpi-drv DRV=<nombre>: compila el driver descrito en
# kernel/linuxkpi/drivers/<nombre>.mk (o tests/linuxkpi/<nombre>/drv.mk).
linuxkpi-drv: tools/kurbuild
	@test -n "$(DRV)" || { echo "uso: make linuxkpi-drv DRV=<nombre>"; exit 2; }
	@$(MAKE) --no-print-directory -f kernel/linuxkpi/drv.mk DRV=$(DRV) KUR_CC="$(KUR_CC)" install

# make nvidia: driver NVIDIA open (Plan_NVIDIA.md N2) -> sysroot/lib/modules/linuxkpi/nvidia.kur.
# Descarga las fuentes y compila nv-kernel.o si faltan; no va en
# `linuxkpi` (la primera vez tarda). Se carga con lkpi.load=linuxkpi,nvidia.
NVKMS_DEBUG ?= 1
# Sin esto "nvidia id" lleva fecha, usuario y maquina: los .kur (y con ellos lib/modules/linuxkpi/id y el
# initrd) cambiarian en cada compilacion y toda actualizacion traeria 24 MiB y pediria reiniciar.
NV_REPRO := NV_BUILD_USER=aurora NV_BUILD_HOST=aurora DATE="echo reproducible"
.PHONY: nvidia nvidia-test nvidia-test-off
nvidia: tools/kurbuild $(LKPI_BUILD)/linuxkpi.kur
	@[ -d build/linuxkpi_src/nvidia-open/src ] || scripts/fetch-linux-drivers.sh
	@scripts/nvidia-src-patch.sh
	@[ -f build/linuxkpi_src/nvidia-open/src/nvidia/_out/Linux_x86_64/nv-kernel.o ] || \
		$(MAKE) --no-print-directory -C build/linuxkpi_src/nvidia-open/src/nvidia $(NV_REPRO) -j$$(nproc)
	@[ build/nvidia-kpi/out/conftest/functions.h -nt scripts/nvidia-conftest.sh ] || scripts/nvidia-conftest.sh
	@scripts/nvidia-kpi-cc.sh | grep -E "^compilan" 
	@scripts/nvidia-link.sh | grep "^OK"
	@mkdir -p $(LKPI_MODDIR)
	@cp -f $(LKPI_BUILD)/linuxkpi.kur $(LKPI_MODDIR)/linuxkpi.kur
	@cp -f build/nvidia-kpi/nvidia.kur $(LKPI_MODDIR)/nvidia.kur
	@if [ "$(NVKMS_DEBUG)" = 1 ]; then \
		[ -f build/linuxkpi_src/nvidia-open/src/nvidia-modeset/_out/dbg/nv-modeset-kernel.o ] || \
		$(MAKE) --no-print-directory -C build/linuxkpi_src/nvidia-open/src/nvidia-modeset DEBUG=1 OUTPUTDIR=_out/dbg $(NV_REPRO) -j$$(nproc) >/dev/null; \
	else \
		[ -f build/linuxkpi_src/nvidia-open/src/nvidia-modeset/_out/Linux_x86_64/nv-modeset-kernel.o ] || \
		$(MAKE) --no-print-directory -C build/linuxkpi_src/nvidia-open/src/nvidia-modeset $(NV_REPRO) -j$$(nproc) >/dev/null; \
	fi
	@scripts/nvidia-modeset-cc.sh | grep -E "^compilan"
	@NVKMS_DEBUG=$(NVKMS_DEBUG) scripts/nvidia-modeset-link.sh | grep "^OK"
	@cp -f build/nvidia-kpi/ms/nvidia-modeset.kur $(LKPI_MODDIR)/nvidia-modeset.kur
	@$(MAKE) --no-print-directory -f kernel/linuxkpi/drv.mk DRV=lkpi_drm KUR_CC="$(KUR_CC)" install
	@mkdir -p build/nvidia-kpi/drm && scripts/nvidia-drm-cc.sh > build/nvidia-kpi/drm/cc.log || { head -20 build/nvidia-kpi/drm/obj/errors.txt; exit 1; }; grep -E "^compilan" build/nvidia-kpi/drm/cc.log
	@scripts/nvidia-drm-link.sh | grep "^OK"
	@cp -f build/nvidia-kpi/drm/nvidia-drm.kur $(LKPI_MODDIR)/nvidia-drm.kur
	@[ -f build/nvidia/firmware/gsp_ga10x.bin ] || scripts/fetch-nvidia.sh
	@mkdir -p sysroot/lib/firmware/nvidia/$(NVIDIA_OPEN_VERSION)
	@cp -f build/nvidia/firmware/gsp_ga10x.bin build/nvidia/firmware/ucodes_ga10x.bin sysroot/lib/firmware/nvidia/$(NVIDIA_OPEN_VERSION)/
	@mkdir -p sysroot/usr/bin
	@$(GLIBC_CC) -static -O1 -Wall -o sysroot/usr/bin/nvctl_test tests/nvidia/nvctl_test.c -Ibuild/linuxkpi_src/nvidia-open/kernel-open/common/inc -Ibuild/linuxkpi_src/nvidia-open/src/common/sdk/nvidia/inc
	@# N4: nvidia-smi real + NVML (glibc; el initrd ya lleva loader y libc). libnvidia-ml se carga por dlopen("libnvidia-ml.so.1").
	@if [ -f build/nvidia/pkg/nvidia-smi ] && [ -f build/nvidia/userlib/libnvidia-ml.so.$(NVIDIA_OPEN_VERSION) ]; then \
		mkdir -p sysroot/usr/lib64 sysroot/lib64; \
		cp -f build/nvidia/pkg/nvidia-smi sysroot/usr/bin/nvidia-smi; \
		cp -f build/nvidia/userlib/libnvidia-ml.so.$(NVIDIA_OPEN_VERSION) sysroot/usr/lib64/; \
		ln -sf libnvidia-ml.so.$(NVIDIA_OPEN_VERSION) sysroot/usr/lib64/libnvidia-ml.so.1; \
		cp -af sysroot/usr/lib64/libnvidia-ml.so* sysroot/lib64/; \
	fi
	@# N5a: pila GL/EGL propietaria de NVIDIA (~210 MB). NVIDIA_GL=0 la omite.
	@if [ "$(NVIDIA_GL)" != "0" ] && [ -f build/nvidia/userlib/libEGL_nvidia.so.$(NVIDIA_OPEN_VERSION) ]; then \
		L=sysroot/usr/lib/x86_64-linux-gnu; U=build/nvidia/userlib; V=$(NVIDIA_OPEN_VERSION); \
		mkdir -p $$L/gbm sysroot/usr/share/glvnd/egl_vendor.d sysroot/usr/share/egl/egl_external_platform.d; \
		for f in libEGL_nvidia.so.$$V libGLESv2_nvidia.so.$$V libGLESv1_CM_nvidia.so.$$V libnvidia-glsi.so.$$V \
		         libnvidia-eglcore.so.$$V libnvidia-glcore.so.$$V libnvidia-gpucomp.so.$$V libnvidia-tls.so.$$V \
		         libnvidia-allocator.so.$$V libnvidia-egl-gbm.so.1.1.3; do cp -f $$U/$$f $$L/ || exit 1; done; \
		ln -sf libEGL_nvidia.so.$$V $$L/libEGL_nvidia.so.0; \
		ln -sf libGLESv2_nvidia.so.$$V $$L/libGLESv2_nvidia.so.2; \
		ln -sf libGLESv1_CM_nvidia.so.$$V $$L/libGLESv1_CM_nvidia.so.1; \
		ln -sf libnvidia-egl-gbm.so.1.1.3 $$L/libnvidia-egl-gbm.so.1; \
		ln -sf libnvidia-allocator.so.$$V $$L/libnvidia-allocator.so.1; \
		ln -sf ../libnvidia-allocator.so.$$V $$L/gbm/nvidia-drm_gbm.so; \
		cp -f build/nvidia/pkg/10_nvidia.json sysroot/usr/share/glvnd/egl_vendor.d/10_nvidia.json; \
		cp -f build/nvidia/pkg/15_nvidia_gbm.json sysroot/usr/share/egl/egl_external_platform.d/15_nvidia_gbm.json; \
		for f in libGLX_nvidia.so.$$V libnvidia-glvkspirv.so.$$V; do cp -f $$U/$$f $$L/ || exit 1; done; \
		ln -sf libGLX_nvidia.so.$$V $$L/libGLX_nvidia.so.0; \
		cp -af libs/glibc/lib/x86_64-linux-gnu/libvulkan.so.1* $$L/; \
		mkdir -p sysroot/lib/x86_64-linux-gnu && cp -af libs/glibc/lib/x86_64-linux-gnu/libvulkan.so.1* sysroot/lib/x86_64-linux-gnu/; \
		mkdir -p sysroot/usr/share/vulkan/icd.d; \
		cp -f build/nvidia/pkg/nvidia_icd.json sysroot/usr/share/vulkan/icd.d/nvidia_icd.json; \
		for f in libnvidia-egl-wayland.so.1.1.20 libnvidia-egl-wayland2.so.1.0.2 libnvidia-wayland-client.so.$$V; do cp -f $$U/$$f $$L/ || exit 1; done; \
		ln -sf libnvidia-egl-wayland.so.1.1.20 $$L/libnvidia-egl-wayland.so.1; \
		ln -sf libnvidia-egl-wayland2.so.1.0.2 $$L/libnvidia-egl-wayland2.so.1; \
		ln -sf libnvidia-wayland-client.so.$$V $$L/libnvidia-wayland-client.so.1; \
		cp -f build/nvidia/pkg/10_nvidia_wayland.json build/nvidia/pkg/09_nvidia_wayland2.json sysroot/usr/share/egl/egl_external_platform.d/; \
	fi
	@rm -f kernel/initrd.tar
	@echo "[NVIDIA] instalado en $(LKPI_MODDIR)/nvidia.kur (arranca con lkpi.load=linuxkpi,nvidia)"

# Prueba de /dev/nvidiactl al arrancar (sin Wayland; la salida va a aurora.log
# por /dev/kmsg). nvidia-test-off la quita para volver al arranque normal.
nvidia-test: nvidia
	@mkdir -p sysroot/system
	@echo /usr/bin/nvctl_test > sysroot/system/boot-tests
	@echo "[NVIDIA] sysroot/system/boot-tests escrito: make iso arrancara nvctl_test sin escritorio"

nvidia-test-off:
	@rm -f sysroot/system/boot-tests kernel/initrd.tar
	@echo "[NVIDIA] boot-tests quitado"

linuxkpi-clean:
	rm -rf $(LKPI_BUILD) $(LKPI_MODDIR)
include kernel/linuxkpi/run.mk
