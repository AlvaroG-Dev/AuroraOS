# Makefile global - Aurora OS



.PHONY: all bootloader bootloader-efi bootloader-bios \
        kernel user user-native user-glibc image iso installer-iso iso_root \
        normal run run-debug run-smp run-smp-debug \
        run-smp-kvm run-smp-kvm-debug run-smp-kvm-ahci run-smp-kvm-ahci-debug \
        run-kvm-ahci run-smp-kvm-ahci-3disk run-smp-kvm-ahci-tap run-smp-kvm-xhci run-smp-kvm-xhci-debug \
        run-iso run-iso-tcg run-iso-as-usb run-smp-kvm-xhci-storage run-smp-kvm-xhci-storage-debug \
        run-bios run-bios-debug run-bios-usb run-smp-kvm-xhci-hub run-smp-kvm-xhci-hub-debug \
        tap-setup tap-teardown tap-status run-smp-kvm-xhci-uas \
        python-stdlib env clean sysroot drivers nvidia assets-check

# ---------------------------------------------------------------------------
# Preparacion del entorno (paquetes del host, sysroot glibc, pila Wayland,
# iconos, discos de prueba...). scripts/setup-env.sh solo actua si falta algo,
# asi que en un build normal cuesta una comprobacion rapida.
#   make env              preparar a mano
#   SKIP_ENV=1 make ...   saltarse la comprobacion
#   WITH_MESA=0 make ...  no bajar Mesa/LLVM (por defecto se incluye, +500 MB)
# ---------------------------------------------------------------------------
env:
	@bash scripts/setup-env.sh

# ---------------------------------------------------------------------------
# SELFHOST=1: modo minimo para compilar AuroraOS DENTRO de AuroraOS
# (Plan_GCC_Autocompilacion.md, punto 3). Sin preparacion de entorno del host
# (apt, Wayland...), sin NVIDIA/Mesa; se usan los binarios ya
# versionados/precompilados. Herramientas: scripts/fetch-devtools.sh.
# ---------------------------------------------------------------------------
# Dentro de AuroraOS (uname -s = Aurora) el modo SELFHOST es el de por defecto.
ifeq ($(shell uname -s 2>/dev/null),Aurora)
SELFHOST ?= 1
endif
ifeq ($(SELFHOST),1)
export SKIP_ENV := 1
WITH_NVIDIA := 0
export WITH_MESA := 0
export SELFHOST
endif

RESOLV_CONF ?= nameserver 1.1.1.1\nnameserver 8.8.8.8\noptions timeout:2 attempts:2\n

# Drivers en Ring 3 (.aur) por defecto. Con =0 se usa el driver del kernel.
# Cada uno instala/borra el marcador /usr/lib/aur/<drv>.user en el initrd.
AHCI_USER ?= 1
XHCI_USER ?= 1
PS2_USER  ?= 1

# ---------------------------------------------------------------------------
# Rutas del bootloader e ISO.
# ---------------------------------------------------------------------------
BOOTX64_EFI     ?= bootloader/efi/BOOTX64.EFI
BIOS_IMG        ?= bootloader/bios/bios.img
KERNEL_ELF      ?= kernel/kernel.elf
AURORA_CONF     ?= bootloader/aurora.conf

EFI_IMG         ?= build/efi.img
ISO_ROOT        ?= build/iso_root
ISO_OUT         ?= aurora.iso

# ---------------------------------------------------------------------------
# all: por defecto genera la ISO completa.
# ---------------------------------------------------------------------------
all: iso

# Añade esto:
normal: iso

# ===========================================================================
# SYSROOT / USERLAND
# ===========================================================================

# Opciones de la ISO "completa". Todo se copia en cada build, sin pasos manuales:
#   WITH_NVIDIA=1  (por defecto) compila e instala nvidia/nvidia-modeset/
#                  nvidia-drm.kur + firmware GSP (primera vez: descarga y tarda).
#                  WITH_NVIDIA=0 lo omite (ISO sin driver NVIDIA).
#   WITH_MESA=1    (por defecto) incluye Mesa/LLVM (OpenGL/EGL por software, +500 MB);
#                  WITH_MESA=0 lo omite. Con Mesa conviene QEMU_MEM=3G.
#   LinuxKPI (i915, drm, ttm, virtio-gpu...) va siempre; WITH_LKPI=0 en setup-env lo omite.
WITH_NVIDIA ?= 1
WITH_MESA ?= 1
# Compilador C del userland glibc y de las pruebas estaticas (ver scripts/glibc-cc.sh).
GLIBC_CC ?= $(shell scripts/glibc-cc.sh)
# OWN_LIBC=1: la ISO lleva la glibc 2.39 construida por el toolchain propio (make toolchain-glibc)
# en lugar de la de libs/glibc (Ubuntu).
OWN_LIBC ?= 1

# Herramientas de desarrollo (gcc, make, nasm, mtools, xorriso...) dentro de la ISO.
WITH_DEVTOOLS ?= 1
# APT/dpkg de Ubuntu 24.04 (misma glibc) para instalar paquetes con red: aurora-pkg.
WITH_APT ?= 1
# Wine 11 (WoW64) para aplicaciones Windows: scripts/fetch-wine.sh (+680 MB).
WITH_WINE ?= 1
# WITH_PULSE=1 (por defecto) instala PulseAudio y alsa-utils: scripts/fetch-pulseaudio.sh. =0 lo omite.
# WITH_FIREFOX=1 (por defecto) instala Firefox (navegador): scripts/fetch-firefox.sh. =0 lo omite.
WITH_FIREFOX ?= 1
WITH_PULSE ?= 1
# WITH_PORTAL=1 (por defecto): D-Bus y portal de escritorio, para que las apps de Linux
# usen el selector de archivos, los avisos y las apps de Aurora. =0 lo omite.
WITH_PORTAL ?= 1
export WITH_NVIDIA
export WITH_MESA

# 'sysroot' es PHONY: antes, si el directorio ya existia make lo daba por
# actualizado y NUNCA recopiaba assets/ ni etc/. Ahora se sincroniza siempre,
# de forma incremental (cp -u: solo lo nuevo o modificado).
sysroot:
	@mkdir -p sysroot/system/icons sysroot/system/wallpapers
	@mkdir -p sysroot/etc
	@mkdir -p sysroot/usr/share sysroot/usr/games
	@if [ ! -f sysroot/system/config.txt ]; then \
		echo "Aurora OS v0.1.0 Initramfs Config" > sysroot/system/config.txt; \
	fi
	@if [ -d assets ]; then \
		echo "[Makefile] Sincronizando assets/ -> sysroot/ (iconos, fondos, marca)..."; \
		cp -auf assets/. sysroot/; \
	fi
	@if [ -d etc ]; then \
		echo "[Makefile] Sincronizando etc/ -> sysroot/etc/..."; \
		cp -auf etc/. sysroot/etc/; \
	fi
	@mkdir -p sysroot/usr/lib && cp -f etc/os-release sysroot/usr/lib/os-release

# Comprueba que lo imprescindible esta en sysroot/ antes de empaquetar el
# initrd: avisa (o falla con STRICT=1) si algo no llego a la ISO.
# Va DESPUES de `env` (scripts/setup-env.sh descarga/compila weston, foot,
# aurora-wayland, modulos GTK/Qt... en precompiled/ si faltan) y acepta que el
# fichero este ya en sysroot/ o aun en precompiled/ (que se copia a sysroot/
# dentro de la receta de initrd.tar, despues de esta comprobacion).
assets-check: sysroot | env
	@missing=0; \
	for f in system/icons/app-terminal.bmp system/icons/app-monitor.bmp \
	         system/icons/folder-icon.bmp system/wallpapers/aurora-viva.bmp \
	         lib/modules/linuxkpi/linuxkpi.kur usr/lib/aur \
	         usr/bin/aurora-wayland usr/bin/weston usr/bin/foot \
	         usr/lib/aurora-gtk/modules/libaurora-theme.so \
	         usr/lib/x86_64-linux-gnu/qt5/plugins/platformthemes/libaurora.so \
	         usr/share/applications; do \
		if [ ! -e "sysroot/$$f" ] && [ ! -e "precompiled/$$f" ]; then echo "[assets-check] FALTA sysroot/$$f"; missing=1; fi; \
	done; \
	if [ "$(WITH_NVIDIA)" = "1" ]; then \
		for f in nvidia nvidia-modeset nvidia-drm; do \
			[ -e "sysroot/lib/modules/linuxkpi/$$f.kur" ] || { echo "[assets-check] FALTA $$f.kur"; missing=1; }; \
		done; \
	fi; \
	if [ "$$missing" = "1" ] && [ "$(STRICT)" = "1" ]; then exit 1; fi; \
	[ "$$missing" = "0" ] && echo "[assets-check] OK" || true

bootloader: bootloader-efi bootloader-bios

bootloader-efi: | env
	$(MAKE) -C bootloader/efi

bootloader-bios: | env
	$(MAKE) -C bootloader/bios

# [FIX] Reglas explícitas para que 'make' sepa cómo generar los archivos
# si los pide como dependencia (ej: desde $(EFI_IMG) o iso_root)
# FORCE: el sub-make decide si hay que reconstruir (antes un BOOTX64.EFI viejo
# sobrevivia a cambios de kernel_boot_info.h y el kernel leia basura).
$(BOOTX64_EFI): FORCE | env
	$(MAKE) -C bootloader/efi

$(BIOS_IMG): FORCE | env
	$(MAKE) -C bootloader/bios

FORCE:

# Imagenes de disco de prueba: las crea scripts/setup-env.sh.
tests/test_disk.img tests/extra_disk.img: | env

# Disco de 45 GB para la mini-VM: sda3 en ext4 con windows.iso y win.img.
#   make vm-disk ISO=~/Descargas/Win10_x64.iso
.PHONY: vm-disk
vm-disk:
	@if [ -z "$(ISO)" ]; then echo "uso: make vm-disk ISO=ruta/a/windows.iso"; exit 1; fi
	@bash scripts/mk_vm_disk.sh "$(ISO)" $(VM_DISK_SIZE) $(VM_GUEST_DISK)

# ---------------------------------------------------------------------------
# Userland: nativo (user/, ABI Aurora) + apps y herramientas estaticas contra
# glibc (user/glibc/). El compilador lo elige scripts/glibc-cc.sh (GLIBC_CC=...).
# Los binarios ya no se versionan: tambien se compilan dentro de AuroraOS (SELFHOST)
# con su gcc nativo.
# ---------------------------------------------------------------------------
user: user-native user-glibc

# Toolchain propio (docs/Plan_Toolchain_glibc.md): cross x86_64-pc-aurora-gnu y glibc 2.39
# construida con el. glibc-cc.sh usa el cross en cuanto existe.
.PHONY: toolchain toolchain-glibc
toolchain:
	bash scripts/build-aurora-toolchain.sh
toolchain-glibc: toolchain
	bash scripts/build-aurora-glibc.sh

user-native: | env
	$(MAKE) -C user all

user-glibc: | env
	@echo "[Makefile] Build userland glibc ($$(scripts/glibc-cc.sh --info 2>&1 | tail -1))..."
	@$(MAKE) -C user/glibc all

# ---------------------------------------------------------------------------
# ELF malformado para probar p_offset + p_filesz fuera del archivo.
# ---------------------------------------------------------------------------
elf_malformed: user
	@if [ -f sysroot/usr/bin/filetest ]; then \
		cp sysroot/usr/bin/filetest sysroot/usr/bin/elf_malformed; \
		printf '\\377\\377\\377\\377\\377\\377\\377\\377' | \
			dd of=sysroot/usr/bin/elf_malformed bs=1 seek=96 count=8 \
			conv=notrunc status=none; \
	fi

# ---------------------------------------------------------------------------
# Python stdlib.
# ---------------------------------------------------------------------------
python-stdlib:
	@if [ -x scripts/fetch-python-stdlib.sh ]; then \
		echo "[Makefile] Fetch Python stdlib..."; \
		scripts/fetch-python-stdlib.sh; \
	else \
		echo "[Makefile]   (scripts/fetch-python-stdlib.sh no existe, saltando)"; \
	fi

# ===========================================================================
# INITRD
# ===========================================================================

# INSTALLER=1: initrd de la ISO instaladora en vivo (sin Qt/GTK/Python/Perl...;
# ver installer/initrd-exclude.txt y docs del instalador). Usar `make installer-iso`.
INSTALLER ?= 0

# ROOT_ON_MEDIA=1 (por omision): el initrd que carga el cargador en RAM es solo el
# MINIMO (aurora-boot + drivers + firmware, ~50 MB; scripts/mk-boot-initrd.sh) y
# la raiz completa va como ext2 de solo lectura (etiqueta AURORALIVE) en el propio
# medio: una particion MBR de la ISO/USB (build/root.img). aurora-boot la monta y
# hace pivot_root; el resto se lee bajo demanda. Asi arrancar ya no exige RAM para
# un initrd de ~2 GB (ni un hueco contiguo de ese tamano por debajo de 4 GiB).
# ROOT_ON_MEDIA=0 vuelve al initrd monolitico (todo el sysroot en RAM).
ROOT_ON_MEDIA ?= 1
ROOT_IMG      ?= build/root.img
ROOT_LABEL    ?= AURORALIVE
BOOT_INITRD   ?= build/boot-initrd.tar
ROOT_ISO_PATH := /aurora-root.img
INITRD_TAR_OPTS := $(if $(filter 1,$(INSTALLER)),--exclude-from=installer/initrd-exclude.txt)

NVIDIA_DEP := $(if $(filter 1,$(WITH_NVIDIA)),nvidia)

initrd.tar: sysroot user elf_malformed python-stdlib drivers $(NVIDIA_DEP) assets-check | env
	@echo "[Makefile] Preparando estructura de sysroot/..."
	@mkdir -p sysroot/usr/local/bin sysroot/usr/local/sbin sysroot/usr/local/lib sysroot/usr/local/share sysroot/usr/local/etc sysroot/usr/local/include sysroot/usr/local/src
	@mkdir -p sysroot/bin sysroot/sbin \
	          sysroot/usr/bin sysroot/usr/sbin \
	          sysroot/lib sysroot/lib64 \
	          sysroot/usr/lib sysroot/usr/lib64 \
	          sysroot/lib/x86_64-linux-gnu \
	          sysroot/usr/lib/x86_64-linux-gnu \
	          sysroot/usr/include \
	          sysroot/usr/share sysroot/usr/games \
	          sysroot/data sysroot/root

	@rm -rf sysroot/tmp sysroot/var sysroot/run sysroot/data/tmp

# ---------------------------------------------------------------------------
# Ficheros estaticos de /etc.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Copiando /etc estaticos..."
	@mkdir -p sysroot/etc
	@mkdir -p sysroot/usr/lib/aur
	@if [ "$(AHCI_USER)" = "1" ]; then \
		echo "[Makefile] AHCI en Ring 3 (ahci.aur): /usr/lib/aur/ahci.user"; \
		echo 1 > sysroot/usr/lib/aur/ahci.user; \
	else \
		rm -f sysroot/usr/lib/aur/ahci.user; \
	fi
	@if [ "$(XHCI_USER)" = "1" ]; then \
		echo "[Makefile] xHCI en Ring 3 (xhci.aur): /usr/lib/aur/xhci.user"; \
		echo 1 > sysroot/usr/lib/aur/xhci.user; \
	else \
		rm -f sysroot/usr/lib/aur/xhci.user; \
	fi
	@if [ "$(PS2_USER)" = "1" ]; then \
		echo "[Makefile] PS/2 en Ring 3 (ps2.aur): /usr/lib/aur/ps2.user"; \
		echo 1 > sysroot/usr/lib/aur/ps2.user; \
	else \
		rm -f sysroot/usr/lib/aur/ps2.user; \
	fi
	@if [ -f /etc/inputrc ]; then \
		cp -f /etc/inputrc sysroot/etc/inputrc; \
	else \
		printf '# /etc/inputrc (default)\nset bell-style none\nset meta-flag on\nset input-meta on\nset output-meta on\nset convert-meta off\n' > sysroot/etc/inputrc; \
	fi
	@if [ -f /etc/nsswitch.conf ]; then \
		cp -f /etc/nsswitch.conf sysroot/etc/nsswitch.conf; \
	else \
		printf 'passwd:     files\ngroup:      files\nshadow:     files\nhosts:      files dns\nservices:   files\nnetworks:   files\n' > sysroot/etc/nsswitch.conf; \
	fi
	@if [ -f /etc/bash.bashrc ]; then \
		cp -f /etc/bash.bashrc sysroot/etc/bash.bashrc; \
	else \
		printf '# /etc/bash.bashrc (default)\n' > sysroot/etc/bash.bashrc; \
	fi
	@if [ -f /usr/share/locale/locale.alias ]; then \
		mkdir -p sysroot/usr/share/locale; \
		cp -f /usr/share/locale/locale.alias sysroot/usr/share/locale/locale.alias; \
	fi
	@if [ -f /usr/share/zoneinfo/UTC ]; then \
		cp -f /usr/share/zoneinfo/UTC sysroot/etc/localtime; \
	fi
	@# Zonas horarias (Configuracion > Fecha y hora): toda la base tzdata (~2 MB).
	@if [ -d /usr/share/zoneinfo ]; then \
		mkdir -p sysroot/usr/share/zoneinfo; \
		cp -rL --preserve=mode,timestamps /usr/share/zoneinfo/. sysroot/usr/share/zoneinfo/ 2>/dev/null || true; \
	else echo "[Makefile]   AVISO: el host no tiene /usr/share/zoneinfo (instala tzdata): Fecha y hora solo tendra UTC"; fi

	@echo "[Makefile] Generando /etc/resolv.conf..."
	@printf '%b' "$(RESOLV_CONF)" > sysroot/etc/resolv.conf

# ---------------------------------------------------------------------------
# Bundle de CAs para TLS.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Copiando bundle de CAs para TLS..."
	@mkdir -p sysroot/etc/ssl/certs
	@found_ca=0; \
	for ca in /etc/ssl/certs/ca-certificates.crt \
	          /etc/pki/tls/certs/ca-bundle.crt \
	          /etc/ssl/ca-bundle.pem; do \
		if [ -f "$$ca" ]; then \
			cp -Lf "$$ca" sysroot/etc/ssl/certs/ca-certificates.crt; \
			echo "[Makefile]   CA bundle: $$ca"; \
			found_ca=1; \
			break; \
		fi; \
	done; \
	if [ "$$found_ca" = "0" ]; then \
		echo "[Makefile]   (WARN) no se encontró CA bundle en el host."; \
		echo "[Makefile]          curl https:// fallará con error 77."; \
	else \
		mkdir -p sysroot/usr/lib/ssl; \
		ln -sfn /etc/ssl/certs/ca-certificates.crt sysroot/usr/lib/ssl/cert.pem; \
		ln -sfn /etc/ssl/certs sysroot/usr/lib/ssl/certs; \
	fi

# ---------------------------------------------------------------------------
# tcc + terminfo. tcc enlaza contra las cabeceras y libc.a de glibc que trae
# WITH_DEVTOOLS (mas abajo); aqui solo va el propio tcc y sus cabeceras internas.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Copiando build/tcc_stage/ (tcc + terminfo)..."
	@if [ -d build/tcc_stage ]; then \
		[ -f build/tcc_stage/usr/bin/tcc ] && cp -f build/tcc_stage/usr/bin/tcc sysroot/usr/bin/ || true; \
		[ -d build/tcc_stage/usr/lib/tcc ] && cp -r build/tcc_stage/usr/lib/tcc/. sysroot/usr/lib/tcc/ || true; \
		[ -d build/tcc_stage/usr/share/terminfo ] && cp -r build/tcc_stage/usr/share/terminfo sysroot/usr/share/ || true; \
	fi

# ---------------------------------------------------------------------------
# frotz + Zork I.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Copiando frotz + Zork I..."
	@[ -f third_party/frotz/frotz ] && cp -f third_party/frotz/frotz sysroot/usr/bin/ || true
	@[ -f third_party/zork1.z3 ] && cp -f third_party/zork1.z3 sysroot/usr/games/ || true

# ---------------------------------------------------------------------------
# libs/ — runtime de otros OS.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Copiando libs/ a sysroot/..."
	@if [ -d libs ]; then \
		find libs -mindepth 1 -maxdepth 1 -type d \
			! -name 'glibc' -exec cp -a {} sysroot/ \; ; \
		if [ -d libs/glibc ]; then \
			for d in lib lib64; do \
				[ -d libs/glibc/$$d ] || continue; \
				cp -a libs/glibc/$$d/. sysroot/$$d/; \
				cp -a libs/glibc/$$d/. sysroot/usr/$$d/; \
			done; \
			echo "[Makefile]   libs glibc -> sysroot/{lib,lib64} y sysroot/usr/{lib,lib64}"; \
			if [ "$(OWN_LIBC)" = "1" ]; then bash scripts/overlay-aurora-glibc.sh sysroot || exit 1; fi; \
		fi; \
	else \
		echo "[Makefile]   (libs/ no existe)"; \
	fi

# ---------------------------------------------------------------------------
# NSS modules de glibc.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Copiando NSS modules de glibc..."
	@mkdir -p sysroot/lib/x86_64-linux-gnu sysroot/usr/lib/x86_64-linux-gnu
	@for lib in libnss_dns.so.2 libnss_files.so.2 libnss_compat.so.2; do \
		for d in /lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu; do \
			if [ -e "$$d/$$lib" ]; then \
				[ -e "sysroot/lib/x86_64-linux-gnu/$$lib" ] || cp -Lf "$$d/$$lib" sysroot/lib/x86_64-linux-gnu/; \
				[ -e "sysroot/usr/lib/x86_64-linux-gnu/$$lib" ] || cp -Lf "$$d/$$lib" sysroot/usr/lib/x86_64-linux-gnu/; \
				echo "[Makefile]   nss: $$lib"; \
				break; \
			fi; \
		done; \
	done

# ---------------------------------------------------------------------------
# libgcc_s.so.1.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Copiando libgcc_s.so.1..."
	@if [ -e sysroot/lib/x86_64-linux-gnu/libgcc_s.so.1 ]; then \
		mkdir -p sysroot/lib64; \
		[ -e sysroot/lib64/libgcc_s.so.1 ] || cp -Lf sysroot/lib/x86_64-linux-gnu/libgcc_s.so.1 sysroot/lib64/; \
		echo "[Makefile]   libgcc_s: la de libs/glibc"; \
	else \
		for d in /lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu /lib64 /usr/lib64 /lib /usr/lib; do \
			if [ -e "$$d/libgcc_s.so.1" ]; then \
				cp -Lf "$$d/libgcc_s.so.1" sysroot/lib/x86_64-linux-gnu/; \
				mkdir -p sysroot/lib64 sysroot/usr/lib/x86_64-linux-gnu; \
				cp -Lf "$$d/libgcc_s.so.1" sysroot/lib64/ 2>/dev/null || true; \
				cp -Lf "$$d/libgcc_s.so.1" sysroot/usr/lib/x86_64-linux-gnu/ 2>/dev/null || true; \
				echo "[Makefile]   libgcc_s (host): $$d"; \
				break; \
			fi; \
		done; \
	fi

# ---------------------------------------------------------------------------
# precompiled/.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Copiando precompiled/ a sysroot/..."
	@if [ -d precompiled ]; then \
		cp -a precompiled/. sysroot/; \
		if [ -d precompiled/lib/x86_64-linux-gnu/security ]; then \
			mkdir -p sysroot/usr/lib/x86_64-linux-gnu/security; \
			cp -a precompiled/lib/x86_64-linux-gnu/security/. sysroot/usr/lib/x86_64-linux-gnu/security/; \
		fi; \
	else \
		echo "[Makefile]   (precompiled/ no existe)"; \
	fi

# ---------------------------------------------------------------------------
# Herramientas de cuentas (login, su, passwd, useradd, sudo) sobre glibc.
# ---------------------------------------------------------------------------
	@scripts/build-users.sh

# ---------------------------------------------------------------------------
# Git HTTP(S) transport helper. Sus dependencias del host NO pisan lo que ya
# puso libs/glibc (libc.so.6, libm...): una libc del host de otra version junto
# al ld.so de libs/glibc rompe todos los programas dinamicos.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Instalando helper HTTP(S) de Git..."
	@helper=/usr/lib/git-core/git-remote-http; \
	host_glibc=$$(getconf GNU_LIBC_VERSION 2>/dev/null | awk '{print $$2}'); \
	guest_glibc=$$(strings -a libs/glibc/lib/x86_64-linux-gnu/libc.so.6 2>/dev/null | sed -n 's/.*release version \([0-9][0-9.]*[0-9]\).*/\1/p' | head -1); \
	if [ -n "$$guest_glibc" ] && [ "$$host_glibc" != "$$guest_glibc" ]; then \
		echo "[Makefile]   AVISO: glibc del host ($$host_glibc) != libs/glibc ($$guest_glibc): se omite el helper HTTP(S) de Git (sus libs del host no cargarian en la ISO)"; \
	else \
	if [ ! -x "$$helper" ]; then \
		echo "[Makefile]   ERROR: no se encontró $$helper"; \
		exit 1; \
	fi; \
	mkdir -p sysroot/usr/lib/git-core \
	         sysroot/lib/x86_64-linux-gnu \
	         sysroot/usr/lib/x86_64-linux-gnu; \
	cp -Lf "$$helper" sysroot/usr/lib/git-core/git-remote-http; \
	ln -sf git-remote-http sysroot/usr/lib/git-core/git-remote-https; \
	ldd "$$helper" | awk '{ for (i = 1; i <= NF; i++) if ($$i ~ /^\//) { print $$i; break } }' | \
	while IFS= read -r dep; do \
		if [ -f "$$dep" ]; then \
			[ -e "sysroot/lib/x86_64-linux-gnu/$$(basename "$$dep")" ] || cp -Lf "$$dep" sysroot/lib/x86_64-linux-gnu/; \
			[ -e "sysroot/usr/lib/x86_64-linux-gnu/$$(basename "$$dep")" ] || cp -Lf "$$dep" sysroot/usr/lib/x86_64-linux-gnu/; \
		fi; \
	done; \
	fi

# ---------------------------------------------------------------------------
# /bin/sh.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Instalando /bin/sh (dash)..."
	@if [ -f sysroot/usr/bin/bash ]; then \
		cp -f sysroot/usr/bin/bash sysroot/bin/bash; \
		rm -f sysroot/bin/sh sysroot/usr/bin/sh; \
		ln -sf bash sysroot/bin/sh; \
		ln -sf bash sysroot/usr/bin/sh; \
	fi

# ---------------------------------------------------------------------------
# .bashrc / .profile.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Creando .bashrc/.profile de root..."
	@mkdir -p sysroot/root
	@[ -f sysroot/root/.bashrc ] || printf '# ~/.bashrc (empty)\n' > sysroot/root/.bashrc
	@[ -f sysroot/root/.profile ] || printf '# ~/.profile (empty)\n' > sysroot/root/.profile

# ---------------------------------------------------------------------------
# /root/hello.c.
# ---------------------------------------------------------------------------
	@if [ ! -f sysroot/root/hello.c ]; then \
		printf '#include <stdio.h>\n\nint main(void) {\n    printf("hola desde codigo JIT\\n");\n    for (int i = 0; i < 5; i++)\n        printf("  iter %%d\\n", i);\n    return 0;\n}\n' > sysroot/root/hello.c; \
	fi

# ---------------------------------------------------------------------------
# /etc/ld.so.cache.
# ---------------------------------------------------------------------------
	@echo "[Makefile] Generando /etc/ld.so.cache..."
	@mkdir -p sysroot/etc/ld.so.conf.d
	@printf '/lib/x86_64-linux-gnu\n/usr/lib/x86_64-linux-gnu\n/lib64\n/usr/lib64\n/lib\n/usr/lib\n' > sysroot/etc/ld.so.conf
	@if command -v ldconfig >/dev/null 2>&1; then \
		ldconfig -r "$(CURDIR)/sysroot" 2>/dev/null \
			&& echo "[Makefile]   ld.so.cache OK" \
			|| echo "[Makefile]   ldconfig falló (no crítico)"; \
	elif [ -x /sbin/ldconfig ]; then \
		/sbin/ldconfig -r "$(CURDIR)/sysroot" 2>/dev/null \
			&& echo "[Makefile]   ld.so.cache OK" \
			|| echo "[Makefile]   ldconfig falló (no crítico)"; \
	else \
		echo "[Makefile]   ldconfig no encontrado (glibc hará probing)"; \
	fi

# ---------------------------------------------------------------------------
# Herramientas de desarrollo en la ISO (Plan_GCC_Autocompilacion.md): gcc/g++ 13,
# binutils, make, nasm, mtools, dosfstools, xorriso, fdisk/gdisk, xxd, gawk,
# bison, flex, m4, bc, patch + gconv. Salen de scripts/fetch-devtools.sh (.deb de
# Ubuntu 24.04, misma glibc que la ISO). WITH_DEVTOOLS=0 las omite (ISO ~260 MB
# mas pequena). Las cabeceras y libc.a de glibc son las que usan gcc y tcc.
# ---------------------------------------------------------------------------
	@if [ "$(WITH_DEVTOOLS)" = "1" ]; then \
		if [ ! -x build/devtools/root/usr/bin/x86_64-linux-gnu-gcc-13 ]; then \
			if [ "$(SELFHOST)" = "1" ] && [ -x /usr/bin/x86_64-linux-gnu-gcc-13 ]; then \
				echo "[Makefile] SELFHOST: reutilizando las devtools del sistema en ejecucion (sin red)"; \
				mkdir -p build/devtools/root/usr; \
				for d in bin sbin lib libexec include share/misc share/bison share/aclocal; do \
					[ -d /usr/$$d ] && { mkdir -p build/devtools/root/usr/$$d; cp -a /usr/$$d/. build/devtools/root/usr/$$d/; }; \
				done; \
			else bash scripts/fetch-devtools.sh || exit 1; fi; \
		fi; \
		echo "[Makefile] Instalando herramientas de desarrollo en la ISO..."; \
		rm -rf sysroot/usr/include; mkdir -p sysroot/usr/include; \
		rm -f sysroot/usr/lib/libc.a sysroot/lib/libc.a; \
		cp -a --update=none build/devtools/root/usr/. sysroot/usr/; \
		for t in gcc cc; do ln -sf x86_64-linux-gnu-gcc-13 sysroot/usr/bin/$$t; done; \
		ln -sf x86_64-linux-gnu-g++-13 sysroot/usr/bin/g++; ln -sf g++ sysroot/usr/bin/c++; \
		ln -sf x86_64-linux-gnu-cpp-13 sysroot/usr/bin/cpp; \
		for t in as ld ar ranlib nm objdump objcopy strip strings readelf size addr2line ld.bfd; do \
			[ -e sysroot/usr/bin/$$t ] || ln -sf x86_64-linux-gnu-$$t sysroot/usr/bin/$$t; done; \
		ln -sf mkfs.fat sysroot/usr/sbin/mkfs.vfat 2>/dev/null || true; \
		ln -sf ../usr/sbin/mkfs.fat sysroot/sbin/mkfs.fat 2>/dev/null || true; \
	fi

# ---------------------------------------------------------------------------
# Codigo fuente de AuroraOS dentro de la ISO (para compilar desde AuroraOS):
# /usr/src/auroraos.tar.gz (codigo) y /usr/src/auroraos.d/ (binarios y cache versionados, en trozos;
# ver scripts/mk-source-tars.py). Se extrae con `aurora-src [dir]`
# (por defecto /root/AuroraOS). WITH_SOURCE=0 lo omite.
# ---------------------------------------------------------------------------
	@if [ "$(WITH_SOURCE)" = "1" ] && git rev-parse --git-dir >/dev/null 2>&1; then \
		echo "[Makefile] Empaquetando codigo fuente en /usr/src..."; \
		mkdir -p sysroot/usr/src sysroot/usr/bin; \
		python3 -I scripts/mk-source-tars.py sysroot/usr/src || exit 1; \
		install -m 755 scripts/aurora-src sysroot/usr/bin/aurora-src; \
		du -sh sysroot/usr/src; \
	fi

# ---------------------------------------------------------------------------
# APT + dpkg de Ubuntu 24.04 (scripts/fetch-apt.sh). Los binarios reales van a
# /usr/lib/aurora-apt/bin y en /usr/bin quedan envoltorios que fijan APT_CONFIG y el
# admindir de dpkg (todo el estado en /usr/lib/aurora-apt: /etc y /var son tmpfs).
# ---------------------------------------------------------------------------
	@if [ "$(WITH_APT)" = "1" ]; then \
		[ -x build/apt/root/usr/bin/apt-get ] || bash scripts/fetch-apt.sh || exit 1; \
		echo "[Makefile] Instalando APT/dpkg + aurora-pkg..."; \
		A=sysroot/usr/lib/aurora-apt; mkdir -p $$A/bin $$A/etc $$A/dpkg $$A/state/lists/partial $$A/cache/archives/partial; \
		cp -a --update=none build/apt/root/usr/. sysroot/usr/; \
		for n in apt apt-get apt-cache apt-config apt-mark apt-key apt-cdrom dpkg dpkg-deb dpkg-query dpkg-divert dpkg-statoverride dpkg-trigger update-alternatives; do \
			[ -e build/apt/root/usr/bin/$$n ] || continue; \
			cp -f build/apt/root/usr/bin/$$n $$A/bin/$$n; \
			install -m 755 installer/apt/wrapper.sh sysroot/usr/bin/$$n; \
		done; \
		install -m 644 installer/apt/apt.conf $$A/apt.conf; \
		install -m 644 installer/apt/sources.list $$A/etc/sources.list; \
		mkdir -p $$A/etc/trusted.gpg.d $$A/etc/sources.list.d $$A/etc/apt.conf.d $$A/etc/preferences.d; touch $$A/etc/apt.conf.d/.keep $$A/etc/sources.list.d/.keep $$A/etc/preferences.d/.keep; cp -f build/apt/root/etc/apt/trusted.gpg.d/*.gpg $$A/etc/trusted.gpg.d/ 2>/dev/null || true; \
		if grep -q '^Package: [^a-z0-9]' installer/apt/status; then echo 'installer/apt/status: nombre de paquete invalido (dpkg no lo abriria)'; exit 1; fi; \
		mkdir -p build/apt; python3 -I scripts/gen-apt-status.py sysroot installer/apt/status build/apt/status.gen build/apt/contents || cp -f installer/apt/status build/apt/status.gen; \
		install -m 644 build/apt/status.gen $$A/dpkg/status; : > $$A/dpkg/available; mkdir -p $$A/dpkg/info $$A/dpkg/updates $$A/dpkg/alternatives; \
		for p in $$(sed -n 's/^Package: //p' build/apt/status.gen); do : > $$A/dpkg/info/$$p.list; done; \
		sed -n 's/^Package: //p' build/apt/status.gen > $$A/fake-packages; \
		install -m 755 installer/apt/aurora-pkg sysroot/usr/bin/aurora-pkg; \
		install -m 755 installer/aurora-appimage-deps sysroot/usr/bin/aurora-appimage-deps; \
		mkdir -p sysroot/usr/sbin; install -m 755 installer/dbus/aurora-dbus sysroot/usr/sbin/aurora-dbus; \
		install -m 755 installer/apt/aurora-diag-code sysroot/usr/bin/aurora-diag-code; \
		install -m 755 installer/aurora-diag-pc sysroot/usr/bin/aurora-diag-pc; \
		install -m 755 installer/aurora-diag-firefox sysroot/usr/bin/aurora-diag-firefox; \
		install -m 755 installer/aurora-diag-chrome sysroot/usr/bin/aurora-diag-chrome; \
		install -m 755 installer/aurora-arranque sysroot/usr/bin/aurora-arranque; \
		install -m 755 installer/aurora-diag-lag sysroot/usr/bin/aurora-diag-lag; \
		install -m 755 installer/aurora-diag-red sysroot/usr/bin/aurora-diag-red; \
		install -m 755 installer/aurora-diag-ext sysroot/usr/bin/aurora-diag-ext; \
		install -m 755 installer/aurora-diag-extview sysroot/usr/bin/aurora-diag-extview; \
		install -m 755 installer/aurora-diag-vscode sysroot/usr/bin/aurora-diag-vscode; \
		install -m 755 installer/aurora-diag-cpp sysroot/usr/bin/aurora-diag-cpp; \
		install -m 755 installer/aurora-diag-audio sysroot/usr/bin/aurora-diag-audio; \
		install -m 755 installer/aurora-store-icons sysroot/usr/bin/aurora-store-icons; \
		mkdir -p sysroot/usr/share/debconf; install -m 644 installer/apt/stubs/confmodule sysroot/usr/share/debconf/confmodule; \
		install -m 755 installer/apt/stubs/deb-systemd-helper sysroot/usr/bin/deb-systemd-helper; \
		for n in deb-systemd-invoke invoke-rc.d update-rc.d; do install -m 755 installer/apt/stubs/aurora-nop sysroot/usr/bin/$$n; done; \
		for n in logger chage; do install -m 755 installer/apt/stubs/aurora-nop sysroot/usr/bin/$$n; done; \
		for n in update-shells initctl ucfr udevadm update-initramfs dpkg-reconfigure debconf-set-selections locale-gen update-locale service systemd-machine-id-setup start-stop-daemon depmod setcap; do install -m 755 installer/apt/stubs/aurora-nop sysroot/usr/bin/$$n; done; \
		for n in systemctl systemd-tmpfiles systemd-sysusers which run-parts ucf chgrp ischroot; do install -m 755 installer/apt/stubs/$$n sysroot/usr/bin/$$n; done; \
		for n in lsb_release pidof runlevel arch sha512sum sha384sum sha224sum; do install -m 755 installer/apt/stubs/$$n sysroot/usr/bin/$$n; done; \
		mkdir -p sysroot/usr/sbin; install -m 755 installer/apt/stubs/nologin sysroot/usr/sbin/nologin; \
		mkdir -p sysroot/usr/sbin sysroot/sbin; \
		for n in groupadd useradd usermod userdel groupdel; do install -m 755 installer/apt/stubs/$$n sysroot/usr/sbin/$$n; done; \
		install -m 644 installer/apt/stubs/aurora-useradd-lib.sh $$A/aurora-useradd-lib.sh; \
		install -m 755 installer/apt/stubs/pam-auth-update sysroot/sbin/pam-auth-update; \
		mkdir -p sysroot/usr/share/perl5/Debconf/Client; install -m 644 installer/apt/stubs/debconf-perl/Debconf/Client/ConfModule.pm sysroot/usr/share/perl5/Debconf/Client/ConfModule.pm; \
		for d in bin sbin; do \
			[ -d sysroot/usr/$$d ] || continue; mkdir -p sysroot/$$d; \
			for f in sysroot/usr/$$d/*; do b=$$(basename $$f); \
				[ -e sysroot/$$d/$$b ] || [ -L sysroot/$$d/$$b ] || ln -s ../usr/$$d/$$b sysroot/$$d/$$b; \
			done; \
		done; \
	fi

# aurora-run (user/glibc/apps/aurora-run): el lanzador que decide si un programa
# es de Aurora, Linux o Windows. Sus reglas por programa: /etc/aurora/run.conf.
	@mkdir -p sysroot/etc/aurora
	@install -m 644 installer/aurora-run/run.conf sysroot/etc/aurora/run.conf
	@install -m 755 installer/aurora-identidad sysroot/usr/bin/aurora-identidad
	@install -m 644 installer/aurora-run/run-defaults.conf sysroot/etc/aurora/run-defaults.conf
# El selector de archivos de Aurora en los programas Tk (TK_LIBRARY, ver installer/tk/tk.tcl).
	@mkdir -p sysroot/usr/share/aurora/tk
	@install -m 644 installer/tk/tk.tcl sysroot/usr/share/aurora/tk/tk.tcl
# Lo mismo para las apps de Flatpak, que no ven /usr (ver installer/dbus/aurora-dbus).
	@mkdir -p sysroot/opt/aurora/caja/gtk sysroot/opt/aurora/caja/tk sysroot/opt/aurora/caja/bin
	@cp -a precompiled/usr/lib/aurora-gtk/. sysroot/opt/aurora/caja/gtk/
	@install -m 644 installer/tk/tk.tcl sysroot/opt/aurora/caja/tk/tk.tcl
	@install -m 755 precompiled/usr/libexec/aurora-portal sysroot/opt/aurora/caja/bin/aurora-portal

# ---------------------------------------------------------------------------
# Wine 11 de Arch (WoW64: programas Windows de 32 y 64 bits con un solo ntdll.so
# de 64 bits) + librerias opcionales de Ubuntu 24.04: scripts/fetch-wine.sh.
# installer/wine: envoltorio que crea el prefijo con la estetica de Aurora
# (aurora-wine + aurora-{dark,light}.reg) y las entradas de Aplicaciones.
# ---------------------------------------------------------------------------
	@if [ "$(WITH_WINE)" = "1" ]; then \
		bash scripts/fetch-wine.sh || exit 1; \
		echo "[Makefile] Instalando Wine..."; \
		cp -a build/wine/root/usr/. sysroot/usr/; \
		python3 -I scripts/patch-wine.py sysroot || exit 1; \
		rm -f sysroot/usr/share/applications/wine.desktop; \
		mkdir -p sysroot/usr/share/aurora/wine sysroot/usr/share/aurora/apps; \
		cp -f installer/wine/*.reg sysroot/usr/share/aurora/wine/ 2>/dev/null || true; \
		for f in installer/wine/*.msstyles.xz; do xz -dc "$$f" > sysroot/usr/share/aurora/wine/$$(basename "$$f" .xz) || exit 1; done; \
		cp -f installer/wine/desktop-wait/aurora-desktop.exe sysroot/usr/share/aurora/wine/ 2>/dev/null || true; \
		for f in installer/wine/*.desktop; do if [ -e "$$f" ]; then install -m 644 "$$f" sysroot/usr/share/applications/; fi; done; \
		for f in installer/wine/aurora-wine installer/wine/aurora-wine-diag; do if [ -e "$$f" ]; then install -m 755 "$$f" sysroot/usr/bin/; fi; done; \
		bash scripts/make-wine-prefix.sh sysroot; \
	fi

# ---------------------------------------------------------------------------
# Navegador web: Firefox oficial de Mozilla + libasound de Ubuntu 24.04
# (scripts/fetch-firefox.sh). installer/firefox: envoltorio /usr/bin/firefox
# (sin sandbox de usuario, Wayland), politicas, prefs por software y entrada en
# Aplicaciones.
# ---------------------------------------------------------------------------
	@if [ "$(WITH_FIREFOX)" = "1" ]; then \
		bash scripts/fetch-firefox.sh || exit 1; \
		echo "[Makefile] Instalando Firefox..."; \
		cp -a build/firefox/root/usr/. sysroot/usr/; \
		install -m 755 installer/firefox/aurora-firefox sysroot/usr/bin/firefox; \
		mkdir -p sysroot/usr/lib/firefox/distribution sysroot/usr/lib/firefox/browser/defaults/preferences; \
		install -m 644 installer/firefox/policies.json sysroot/usr/lib/firefox/distribution/policies.json; \
		install -m 644 installer/firefox/aurora.js sysroot/usr/lib/firefox/browser/defaults/preferences/aurora.js; \
		mkdir -p sysroot/usr/lib/firefox/defaults/pref; \
		install -m 644 installer/firefox/aurora-autoconfig.js sysroot/usr/lib/firefox/defaults/pref/aurora-autoconfig.js; \
		install -m 644 installer/firefox/aurora.cfg sysroot/usr/lib/firefox/aurora.cfg; \
		sh installer/aurora-identidad arreglar sysroot/usr/lib/firefox; \
		mkdir -p sysroot/usr/share/applications; \
		install -m 644 installer/firefox/firefox.desktop sysroot/usr/share/applications/firefox.desktop; \
		install -m 755 installer/firefox/firefox-gpu sysroot/usr/bin/firefox-gpu; \
		install -m 644 installer/firefox/firefox-gpu.desktop sysroot/usr/share/applications/firefox-gpu.desktop; \
		install -m 755 installer/firefox/firefox-sw sysroot/usr/bin/firefox-sw; \
		install -m 644 installer/firefox/firefox-sw.desktop sysroot/usr/share/applications/firefox-sw.desktop; \
		mkdir -p sysroot/usr/share/aurora; grep -q '^Navegador|' sysroot/usr/share/aurora/dock.conf 2>/dev/null || echo 'Navegador|firefox|Fx|FF7139|/system/icons/app-firefox.bmp|/usr/bin/firefox' >> sysroot/usr/share/aurora/dock.conf; \
		for s in 16 32 48 64 128; do \
			mkdir -p sysroot/usr/share/icons/hicolor/$${s}x$${s}/apps; \
			install -m 644 build/firefox/root/usr/lib/firefox/browser/chrome/icons/default/default$$s.png sysroot/usr/share/icons/hicolor/$${s}x$${s}/apps/firefox.png; \
		done; \
	fi

# ---------------------------------------------------------------------------
# Servidor de sonido: PulseAudio (lo unico por lo que Firefox saca sonido) y
# alsa-utils. Las librerias que la ISO ya trae no se pisan (cp -n).
# installer/pulse: configuracion; aurora-pulseaudio busca las tarjetas sin udev.
# ---------------------------------------------------------------------------
	@if [ "$(WITH_PULSE)" = "1" ]; then \
		bash scripts/fetch-pulseaudio.sh || exit 1; \
		echo "[Makefile] Instalando PulseAudio..."; \
		cp -an build/pulse/root/usr/. sysroot/usr/ || true; \
		mkdir -p sysroot/etc/pulse sysroot/etc/alsa/conf.d; \
		install -m 644 installer/pulse/daemon.conf installer/pulse/client.conf sysroot/etc/pulse/; \
		install -m 644 installer/pulse/99-aurora-pulse.conf sysroot/etc/alsa/conf.d/; \
		install -m 755 installer/pulse/aurora-pulseaudio sysroot/usr/bin/aurora-pulseaudio; \
		test -x sysroot/usr/bin/pulseaudio || exit 1; \
	fi

# ---------------------------------------------------------------------------
# Escritorio para las apps de Linux: bus D-Bus, xdg-desktop-portal y quien contesta,
# aurora-portal (selector de archivos, abrir con, avisos, claro/oscuro).
# ---------------------------------------------------------------------------
	@if [ "$(WITH_PORTAL)" = "1" ]; then \
		bash scripts/fetch-portal.sh || exit 1; \
		echo "[Makefile] Instalando el portal de escritorio..."; \
		cp -an build/portal/root/usr/. sysroot/usr/ || true; \
		cp -an build/portal/root/etc/. sysroot/etc/ || true; \
		for l in build/portal/root/usr/lib/x86_64-linux-gnu/libdbus-1.so.3*; do \
			for d in lib usr/lib; do cp -af $$l sysroot/$$d/x86_64-linux-gnu/; done; \
		done; \
		mkdir -p sysroot/usr/share/xdg-desktop-portal/portals sysroot/usr/share/dbus-1/services sysroot/usr/local/bin; \
		install -m 644 installer/portal/aurora.portal sysroot/usr/share/xdg-desktop-portal/portals/; \
		install -m 644 installer/portal/portals.conf sysroot/usr/share/xdg-desktop-portal/; \
		install -m 644 installer/portal/*.service sysroot/usr/share/dbus-1/services/; \
		ln -sf /usr/libexec/aurora-open sysroot/usr/local/bin/xdg-open; \
		cp -f sysroot/usr/bin/xdg-open sysroot/usr/libexec/aurora-open; \
		test -x sysroot/usr/bin/dbus-daemon && test -x sysroot/usr/libexec/aurora-portal || exit 1; \
	fi

	@# Identidad del juego de modulos (aurora-boot la compara antes de cargar los de la raiz).
	@scripts/mk-modules-id.sh sysroot

# ---------------------------------------------------------------------------
# ISO instaladora: motor aurora-install + lo necesario para dejar un disco
# arrancable (kernel, cargador UEFI, initrd minimo con aurora-boot, aurora.conf).
# En una build normal se retiran para que no engorden la ISO completa.
# ---------------------------------------------------------------------------
	@if [ "$(INSTALLER)" = "1" ]; then \
		echo "[Makefile] INSTALLER: preparando /usr/share/aurora-installer..."; \
		$(MAKE) -C bootloader/efi >/dev/null && $(MAKE) -C bootloader/bios >/dev/null && $(MAKE) -C kernel >/dev/null || exit 1; \
		mkdir -p sysroot/usr/share/aurora-installer sysroot/usr/sbin; \
		install -m 755 scripts/aurora-install sysroot/usr/sbin/aurora-install; \
		cp -f $(BOOTX64_EFI) $(KERNEL_ELF) sysroot/usr/share/aurora-installer/; \
		cp -f bootloader/bios/stage1_mbr.bin bootloader/bios/stage2.bin sysroot/usr/share/aurora-installer/; \
		cp -f $(AURORA_CONF) sysroot/usr/share/aurora-installer/aurora.conf; \
		echo 1 > sysroot/etc/aurora-installer; \
		mkdir -p sysroot/system/brand && cp -f assets/brand/aurora-emblem-192.argb sysroot/system/brand/; \
		scripts/mk-boot-initrd.sh sysroot sysroot/usr/share/aurora-installer/boot-initrd.tar || exit 1; \
	else \
		rm -rf sysroot/usr/share/aurora-installer sysroot/usr/sbin/aurora-install sysroot/etc/aurora-installer sysroot/system/brand; \
	fi

	@# aurora-update (canal dev): cliente + clave publica (installer/update-dev.pub, ver docs/Plan_Actualizaciones_Dev.md)
	@install -D -m 755 scripts/aurora-update sysroot/usr/sbin/aurora-update
	@install -D -m 755 scripts/aurora-disk sysroot/usr/sbin/aurora-disk
	@mkdir -p sysroot/usr/share/aurora-update
	@# Valores de fabrica de /etc para aurora-update (aurora-etc los compara con los del equipo).
	@# Fuera lo que es de cada instalacion o secreto: contraseñas, fstab, red, sudo sin contraseña.
	@rm -rf sysroot/usr/share/aurora/etc; mkdir -p sysroot/usr/share/aurora/etc; \
		tar -C sysroot/etc $(foreach f,shadow gshadow fstab resolv.conf hostname machine-id localtime timezone ld.so.cache mtab sudo-nopasswd aurora/sandbox aurora-installer,--exclude=./$(f)) -cf - . | tar -C sysroot/usr/share/aurora/etc -xf -
	@if [ -f installer/update-dev.pub ]; then install -m 644 installer/update-dev.pub sysroot/usr/share/aurora-update/dev.pub; else echo "[Makefile] AVISO: falta installer/update-dev.pub: aurora-update no podra verificar nada (scripts/mk-update-bundle.sh --genkey)"; fi
	@[ "$(OWN_LIBC)" = "1" ] || scripts/check-sysroot-libc.sh
	@scripts/mk-update-bundle.sh --embed --sysroot sysroot
ifeq ($(ROOT_ON_MEDIA),1)
	@mkdir -p build
	scripts/mk-boot-initrd.sh sysroot $(BOOT_INITRD)
	scripts/mk-root-img.sh sysroot $(ROOT_IMG) $(ROOT_LABEL) $(if $(filter 1,$(INSTALLER)),installer/initrd-exclude.txt)
else
	tar --format=ustar --owner=0 --group=0 $(INITRD_TAR_OPTS) -cf kernel/initrd.tar -C sysroot .
	@ls -lh kernel/initrd.tar
endif

kernel: initrd.tar
	$(MAKE) -C kernel

# ===========================================================================
# ISO — estilo Windows/Linux:
#   - efi.img contiene BOOTX64.EFI + kernel.elf + aurora.conf dentro.
#   - La ISO9660 solo contiene efi.img. NO dependemos de que el firmware
#     sepa leer ISO9660: solo FAT, que es lo único garantizado por UEFI.
# ===========================================================================

ifeq ($(ROOT_ON_MEDIA),1)
ESP_INITRD := $(BOOT_INITRD)
else
ESP_INITRD := kernel/initrd.tar
endif

$(EFI_IMG): kernel initrd.tar $(BOOTX64_EFI) $(BIOS_IMG) $(AURORA_CONF)
	@mkdir -p build
	@conf=$(AURORA_CONF); \
	 if [ "$(ROOT_ON_MEDIA)" = "1" ]; then \
	   awk -v add="root=LABEL=$(ROOT_LABEL) rootwait=60" 'BEGIN{d=0} /^cmdline=/{ if ($$0 !~ /(^| )root=/) $$0=$$0" "add; d=1 } {print} END{ if(!d) print "cmdline=" add }' $(AURORA_CONF) > build/aurora-live.conf; \
	   conf=build/aurora-live.conf; \
	 fi; \
	 bs=$$(stat -c%s $(KERNEL_ELF)); \
	 is=$$(stat -c%s $(ESP_INITRD)); \
	 total=$$((bs + is)); \
	 size_mb=$$(awk "BEGIN { print int($$total/1048576) + 32 }"); \
	 if [ $$size_mb -lt 64 ]; then size_mb=64; fi; \
	 echo "[ISO] Creando $(EFI_IMG) (FAT16, $${size_mb} MB)..."; \
	 rm -f $(EFI_IMG); \
	 dd if=/dev/zero of=$(EFI_IMG) bs=1M count=$$size_mb status=none; \
	 mkfs.fat -F 16 -n EFIBOOT $(EFI_IMG) >/dev/null; \
	 mmd -i $(EFI_IMG) ::/EFI; \
	 mmd -i $(EFI_IMG) ::/EFI/BOOT; \
	 mmd -i $(EFI_IMG) ::/aurora; \
	 mcopy -i $(EFI_IMG) $(BOOTX64_EFI)      ::/EFI/BOOT/BOOTX64.EFI; \
	 mcopy -i $(EFI_IMG) $(KERNEL_ELF)       ::/aurora/kernel.elf; \
	 mcopy -i $(EFI_IMG) $(ESP_INITRD)       ::/aurora/initrd.tar; \
	 mcopy -i $(EFI_IMG) $$conf              ::/aurora/aurora.conf; \
	 echo "[ISO] $(EFI_IMG) listo:"; \
	 ls -lh $(EFI_IMG)

iso_root: $(EFI_IMG) $(BOOTX64_EFI) $(BIOS_IMG)
	@rm -rf $(ISO_ROOT)
	@mkdir -p $(ISO_ROOT)/EFI/BOOT $(ISO_ROOT)/boot
	@cp $(EFI_IMG)     $(ISO_ROOT)/efi.img
	@cp $(BOOTX64_EFI) $(ISO_ROOT)/EFI/BOOT/BOOTX64.EFI
	@cp $(BIOS_IMG)    $(ISO_ROOT)/boot/bios.img
	@echo "[ISO] $(ISO_ROOT) preparado:"
	@ls -lh $(ISO_ROOT)/efi.img $(ISO_ROOT)/EFI/BOOT/BOOTX64.EFI $(ISO_ROOT)/boot/bios.img

# ---------------------------------------------------------------------------
# WITH_SOURCE=1 (por defecto; tambien controla /usr/src/auroraos.tar.gz + aurora-src
# del initrd, que sirve con -cdrom): la particion de datos (ext2) lleva el arbol de
# fuentes del repo en /data/AuroraOS (solo ficheros versionados, sin .git), listo
# para compilar dentro de AuroraOS (make SELFHOST=1 iso). Necesita ~1 GB de
# fuentes + espacio de trabajo: USB_DATA_MB=3072. WITH_SOURCE=0 -> 64 MB.
WITH_SOURCE ?= 1
SRC_DATA_MB ?= 3072
USB_DATA_MB ?= $(if $(filter ext2-1 ext4-1,$(USB_DATA_FS)-$(WITH_SOURCE)),$(SRC_DATA_MB),64)
# Sistema de ficheros de la particion de datos (AURORADATA): ext4 (por defecto,
# con journal jbd2: tras un corte de luz se repara solo al montar; uid/gid/modos
# reales; necesita mke2fs/e2fsprogs), ext2 o fat32. Ver docs/Plan_Ext2.md y docs/Plan_Ext4.md.
USB_DATA_FS ?= ext4

# aurora.iso: ISO híbrida (BIOS + UEFI) para CD y USB.
# ---------------------------------------------------------------------------
$(ISO_OUT): iso_root
	@echo "[ISO] Generando $(ISO_OUT) con xorriso (BIOS + UEFI)..."
	@# ROOT_ON_MEDIA=1: la raiz ext2 (root.img) va como fichero de la ISO y se
	@# anuncia ademas como particion MBR (mas abajo) para que el kernel la vea
	@# como disco tanto en un USB (volcado de la ISO) como en un CD.
	@xorriso -as mkisofs \
		-V "AURORA_OS" \
		-R -J -joliet-long -iso-level 3 \
		-b boot/bios.img -no-emul-boot -boot-load-size 128 \
		-eltorito-alt-boot \
		-e efi.img -no-emul-boot \
		-o $(ISO_OUT) \
		$(if $(filter 1,$(ROOT_ON_MEDIA)),-graft-points /=$(ISO_ROOT) $(ROOT_ISO_PATH)=$(ROOT_IMG),$(ISO_ROOT))

	@echo "[ISO] Convirtiendo en ISO híbrida (BIOS desde USB)..."
	@mkdir -p build
	@# 1. Obtener LBA del efi.img a partir del catálogo El Torito
	@EFI_LBA_2048=$$(xorriso -indev $(ISO_OUT) -report_el_torito plain 2>/dev/null | awk '/UEFI/ {print $$NF}'); \
	 EFI_LBA=$$((EFI_LBA_2048 * 4)); \
	 EFI_SIZE=$$(stat -c%s build/efi.img); \
	 EFI_SECTORS=$$((EFI_SIZE / 512)); \
	 echo "  [ISO] efi.img en LBA $$EFI_LBA_2048 (2048B) -> LBA $$EFI_LBA (512B, $$EFI_SECTORS sectores)"; \
	 \
	 echo "  [ISO] Calculando CHS para LBA $$EFI_LBA (para contentar a Rufus)"; \
	 S=$$(( (EFI_LBA % 63) + 1 )); \
	 H=$$(( (EFI_LBA / 63) % 255 )); \
	 C=$$(( EFI_LBA / 16065 )); \
	 C_H=$$(( C >> 8 )); \
	 C_L=$$(( C & 0xFF )); \
	 S_H=$$(( S + (C_H << 6) )); \
	 printf "  [ISO] CHS generado: C=$$C H=$$H S=$$S (bytes: %02x %02x %02x)\n" $$H $$S_H $$C_L; \
	 \
	 echo "  [ISO] Inyectando stage1_mbr.bin en LBA 0"; \
	 dd if=bootloader/bios/stage1_mbr.bin of=$(ISO_OUT) bs=512 count=1 conv=notrunc status=none; \
	 \
	 echo "  [ISO] Generando y inyectando tabla de particiones MBR"; \
	 printf "80 %02x %02x %02x 0c fe ff ff" $$H $$S_H $$C_L > build/mbr_part.hex; \
	 printf "%02x%02x%02x%02x " \
	     $$((EFI_LBA & 0xFF)) $$(((EFI_LBA >> 8) & 0xFF)) \
	     $$(((EFI_LBA >> 16) & 0xFF)) $$(((EFI_LBA >> 24) & 0xFF)) >> build/mbr_part.hex; \
	 printf "%02x%02x%02x%02x\n" \
	     $$((EFI_SECTORS & 0xFF)) $$(((EFI_SECTORS >> 8) & 0xFF)) \
	     $$(((EFI_SECTORS >> 16) & 0xFF)) $$(((EFI_SECTORS >> 24) & 0xFF)) >> build/mbr_part.hex; \
	 xxd -r -p build/mbr_part.hex build/mbr_part.bin; \
	 dd if=build/mbr_part.bin of=$(ISO_OUT) bs=1 seek=446 conv=notrunc status=none; \
	 \
	 echo "  [ISO] Inyectando stage2-iso.bin en LBA 1"; \
	 dd if=bootloader/bios/stage2-iso.bin of=$(ISO_OUT) bs=512 seek=1 conv=notrunc status=none

	@# ROOT_ON_MEDIA=1: particion 2 = root.img (ext2, tipo 0x83) dentro de la ISO, y
	@# firma de disco MBR aleatoria (bytes 440..443): el cargador la pasa al kernel
	@# (kernel_boot_info.boot_dev_*) para reconocer el disco del que se arranco.
	@if [ "$(ROOT_ON_MEDIA)" = "1" ]; then \
	 lba2k=$$(xorriso -indev $(ISO_OUT) -find $(ROOT_ISO_PATH) -exec report_lba 2>/dev/null | awk -F' *, *' '/^File data lba:/ {print $$2; exit}'); \
	 [ -n "$$lba2k" ] || { echo "[ISO] ERROR: no se encuentra $(ROOT_ISO_PATH) en la ISO"; exit 1; }; \
	 rlba=$$((lba2k * 4)); rsec=$$(( $$(stat -c%s $(ROOT_IMG)) / 512 )); \
	 echo "  [ISO] raiz $(ROOT_LABEL): LBA $$lba2k (2048B) -> $$rlba (512B), $$rsec sectores (particion 2)"; \
	 printf "00 fe ff ff 83 fe ff ff" > build/mbr_part_root.hex; \
	 printf " %02x%02x%02x%02x" $$((rlba & 255)) $$(((rlba >> 8) & 255)) $$(((rlba >> 16) & 255)) $$(((rlba >> 24) & 255)) >> build/mbr_part_root.hex; \
	 printf " %02x%02x%02x%02x\n" $$((rsec & 255)) $$(((rsec >> 8) & 255)) $$(((rsec >> 16) & 255)) $$(((rsec >> 24) & 255)) >> build/mbr_part_root.hex; \
	 xxd -r -p build/mbr_part_root.hex build/mbr_part_root.bin; \
	 dd if=build/mbr_part_root.bin of=$(ISO_OUT) bs=1 seek=462 conv=notrunc status=none; \
	 head -c 4 /dev/urandom | od -An -tx1 | tr -d ' \n' > build/mbr_sig.hex; \
	 xxd -r -p build/mbr_sig.hex build/mbr_sig.bin; \
	 dd if=build/mbr_sig.bin of=$(ISO_OUT) bs=1 seek=440 conv=notrunc status=none; \
	fi

	@# Particion 2 (FAT32 "AURORADATA") al final de la imagen: al volcar la ISO
	@# a un USB el kernel la monta en /data y ahi escribe el log en vivo
	@# (cmdline klog.file=/data/aurora.log). USB_DATA_MB=0 la desactiva.
	@# USB_DATA_FS=ext2 formatea esa particion como ext2 (tipo MBR 0x83).
	@if [ "$(USB_DATA_MB)" != "0" ]; then \
	 echo "[ISO] Anadiendo particion de datos $(USB_DATA_FS) ($(USB_DATA_MB) MB) para el log..."; \
	 iso_sz=$$(stat -c%s $(ISO_OUT)); \
	 start_mb=$$(( (iso_sz + 1048575) / 1048576 )); \
	 dd if=/dev/null of=$(ISO_OUT) bs=1M seek=$$start_mb count=0 status=none; \
	 rm -f build/usbdata.img; \
	 dd if=/dev/zero of=build/usbdata.img bs=1M count=$(USB_DATA_MB) status=none; \
	 if [ "$(USB_DATA_FS)" = "ext2" ] || [ "$(USB_DATA_FS)" = "ext4" ]; then \
	   export PATH="$$PATH:/sbin:/usr/sbin"; \
	   command -v mke2fs >/dev/null || { echo "[ISO] ERROR: USB_DATA_FS=$(USB_DATA_FS) necesita mke2fs (paquete e2fsprogs)"; exit 1; }; \
	   srcopt=""; \
	   if [ "$(WITH_SOURCE)" = "1" ]; then \
	     echo "[ISO] Copiando fuentes del repo a /AuroraOS de la particion de datos..."; \
	     rm -rf build/src_tree; mkdir -p build/src_tree/AuroraOS; \
	     if git rev-parse --git-dir >/dev/null 2>&1; then \
	       git ls-files -z --exclude-standard | tar --null -T - --exclude='build/capturas' --exclude='build/*.png' -cf - 2>/dev/null | tar -xf - -C build/src_tree/AuroraOS || exit 1; \
	     else \
	       tar --exclude=./build --exclude=./sysroot --exclude=./aurora.iso --exclude=./kernel/initrd.tar -cf - . | tar -xf - -C build/src_tree/AuroraOS || exit 1; \
	     fi; \
	     srcopt="-d build/src_tree"; \
	   fi; \
	   if [ "$(USB_DATA_FS)" = "ext4" ]; then \
	     dfeat=none,has_journal,extent,flex_bg,huge_file,dir_nlink,extra_isize,metadata_csum,sparse_super,large_file,filetype,ext_attr,dir_index; \
	   else \
	     dfeat=none,sparse_super,large_file,filetype,ext_attr,dir_index; \
	   fi; \
	   mke2fs -q -F -t $(USB_DATA_FS) -b 4096 -I 256 -L AURORADATA -m 0 -O $$dfeat -E root_owner=0:0 $$srcopt build/usbdata.img || exit 1; \
	   rm -rf build/src_tree; \
	   echo "[ISO] $(USB_DATA_FS) creado: $$(dumpe2fs -h build/usbdata.img 2>/dev/null | grep -i '^Filesystem features' | tr -s ' ')"; \
	   ptype=83; \
	 else \
	   mkfs.fat -F 32 -n AURORADATA build/usbdata.img >/dev/null; \
	   ptype=0c; \
	 fi; \
	 cat build/usbdata.img >> $(ISO_OUT); \
	 start_lba=$$((start_mb * 2048)); n_sec=$$(( $(USB_DATA_MB) * 2048 )); \
	 printf "00 fe ff ff $$ptype fe ff ff" > build/mbr_part2.hex; \
	 printf " %02x%02x%02x%02x" $$((start_lba & 255)) $$(((start_lba >> 8) & 255)) $$(((start_lba >> 16) & 255)) $$(((start_lba >> 24) & 255)) >> build/mbr_part2.hex; \
	 printf " %02x%02x%02x%02x\n" $$((n_sec & 255)) $$(((n_sec >> 8) & 255)) $$(((n_sec >> 16) & 255)) $$(((n_sec >> 24) & 255)) >> build/mbr_part2.hex; \
	 xxd -r -p build/mbr_part2.hex build/mbr_part2.bin; \
	 dd if=build/mbr_part2.bin of=$(ISO_OUT) bs=1 seek=$(if $(filter 1,$(ROOT_ON_MEDIA)),478,462) conv=notrunc status=none; \
	 fi

	@echo "[ISO] $(ISO_OUT) listo para CD/USB:"
	@ls -lh $(ISO_OUT)

# ISO de diagnostico para crocus (3D por hardware de la i915): igual que la ISO
# normal pero con aur.gpu3d=1. Si el kernel cae, la pantalla muestra el panic
# con simbolos, todos los registros y los ultimos eventos de GPU/fork/mmap.
# Uso: make crocus-diag  ->  aurora-crocus-diag.iso
CROCUS_DIAG_ISO ?= aurora-crocus-diag.iso
crocus-diag:
	@# vma_set_file() cambio de inline a funcion en un .h que las reglas de linuxkpi
	@# no vigilan: sin limpiar, el i915 seguiria usando la version vieja.
	$(MAKE) --no-print-directory linuxkpi-clean
	@mkdir -p build
	@awk '/^cmdline=/{print $$0 " aur.gpu3d=1 aur.flight=1 lkpi.slab_debug=1 aur.nmiwd=1 aur.hangdump=1"; d=1; next} {print} END{if(!d) print "cmdline=aur.gpu3d=1 aur.flight=1 lkpi.slab_debug=1 aur.nmiwd=1 aur.hangdump=1"}' $(AURORA_CONF) > build/aurora-crocus-diag.conf
	$(MAKE) --no-print-directory AURORA_CONF=build/aurora-crocus-diag.conf ISO_OUT=$(CROCUS_DIAG_ISO) $(CROCUS_DIAG_ISO)

# ISO instaladora ligera (aurora-installer.iso): solo lo esencial para instalar.
INSTALLER_ISO ?= aurora-installer.iso
installer-iso:
	@mkdir -p build
	@sed 's/^cmdline=.*/& aur.kiosk=1 aur.mode=installer/' $(AURORA_CONF) > build/aurora-installer.conf
	$(MAKE) INSTALLER=1 WITH_DEVTOOLS=0 WITH_MESA=0 WITH_NVIDIA=0 WITH_SOURCE=0 \
	        USB_DATA_MB=0 AURORA_CONF=build/aurora-installer.conf \
	        ISO_OUT=$(INSTALLER_ISO) $(INSTALLER_ISO)

# Arrancar la ISO instaladora en QEMU con un disco SATA (AHCI) virtual vacio donde instalar.
#   make run-installer       UEFI (OVMF)       <- la ruta soportada por el instalador
#   make run-installer-bios  BIOS (SeaBIOS)    <- arranca el live; el instalador aun
#                                                 solo escribe discos UEFI (ESP+GPT)
# INSTALLER_DISK_GB (def. 8) fija el tamano; el disco se conserva entre ejecuciones
# (borrarlo: make installer-disk-clean). Tras instalar, arranca el disco instalado
# sin la ISO con:  make run-installer-disk
INSTALLER_DISK    ?= build/installer-disk.img
INSTALLER_DISK_GB ?= 8
QEMU_INST_ACCEL   ?= $(QEMU_ACCEL)

$(INSTALLER_DISK):
	@mkdir -p build
	truncate -s $(INSTALLER_DISK_GB)G $@

installer-disk-clean:
	rm -f $(INSTALLER_DISK) build/installer_vars.fd

run-installer: $(INSTALLER_ISO) $(INSTALLER_DISK)
	@cp -f /usr/share/OVMF/OVMF_VARS_4M.fd build/installer_vars.fd   # NVRAM limpia: sin entradas de arranque viejas, OVMF busca \EFI\BOOT\BOOTX64.EFI
	qemu-system-x86_64 \
		-drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
		-drive if=pflash,format=raw,file=build/installer_vars.fd \
		-m $(QEMU_MEM) -no-reboot -no-shutdown \
		$(QEMU_NET_SLIRP) $(QEMU_INST_ACCEL) -smp 4 \
		-cdrom $(INSTALLER_ISO) \
		-device ahci,id=ahci_inst -drive if=none,id=sata_inst,file=$(INSTALLER_DISK),format=raw \
		-device ide-hd,drive=sata_inst,bus=ahci_inst.0 \
		-serial stdio

run-installer-bios: $(INSTALLER_ISO) $(INSTALLER_DISK)
	qemu-system-x86_64 \
		-m $(QEMU_MEM) -no-reboot -no-shutdown \
		$(QEMU_NET_SLIRP) $(QEMU_INST_ACCEL) -smp 4 \
		-cdrom $(INSTALLER_ISO) \
		-device ahci,id=ahci_inst -drive if=none,id=sata_inst,file=$(INSTALLER_DISK),format=raw \
		-device ide-hd,drive=sata_inst,bus=ahci_inst.0 \
		-boot d -serial stdio

# Arrancar solo el disco ya instalado (UEFI, sin ISO).
run-installer-disk: $(INSTALLER_DISK)
	@cp -f /usr/share/OVMF/OVMF_VARS_4M.fd build/installer_vars.fd   # NVRAM limpia: sin entradas de arranque viejas, OVMF busca \EFI\BOOT\BOOTX64.EFI
	qemu-system-x86_64 \
		-drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
		-drive if=pflash,format=raw,file=build/installer_vars.fd \
		-m $(QEMU_MEM) -no-reboot -no-shutdown \
		$(QEMU_NET_SLIRP) $(QEMU_INST_ACCEL) -smp 4 \
		-device ahci,id=ahci_inst -drive if=none,id=sata_inst,file=$(INSTALLER_DISK),format=raw \
		-device ide-hd,drive=sata_inst,bus=ahci_inst.0 \
		-serial stdio

.PHONY: run-installer run-installer-bios run-installer-disk installer-disk-clean

# Alias.
iso: $(ISO_OUT)
image: $(ISO_OUT)

# ===========================================================================
# QEMU
# ===========================================================================

# RAM del guest. Con ROOT_ON_MEDIA=1 (por omision) el initrd es de ~50 MB y
# basta con 2G (la raiz se lee de la ISO bajo demanda); con ROOT_ON_MEDIA=0 el
# initrd (~2 GB) se carga entero en memoria y hacen falta ~6G.
QEMU_MEM ?= 3G

# Aceleracion para 'run' / 'run-smp': KVM si /dev/kvm es accesible (el
# compositor va fluido), y TCG puro si no (muy lento: el raton se atasca).
# Forzar uno u otro:  make run QEMU_ACCEL="-cpu max"
QEMU_ACCEL ?= $(shell [ -w /dev/kvm ] && echo "-enable-kvm -cpu host" || echo "-cpu max")

QEMU_FLAGS_COMMON = \
	-drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
	-drive if=pflash,format=raw,file=OVMF_VARS.fd \
	-m $(QEMU_MEM) \
	-no-reboot -no-shutdown

QEMU_FLAGS_DEBUG = \
	-debugcon file:debug.log \
	-d int,cpu_reset \
	-D qemu_debug.log \
	-s -S

QEMU_FLAGS_KVM = \
	-enable-kvm \
	-cpu host

# En q35 el -cdrom cuelga del AHCI integrado como ATAPI, y ahci.aur solo sirve discos:
# con la raiz en el medio (ROOT_ON_MEDIA=1) aurora-boot no la encontraba. La ISO es
# hibrida (la raiz es su particion 2), asi que ademas se presenta como disco.
QEMU_ISO_DISK = -drive if=none,id=isodisk,format=raw,snapshot=on,file=$(ISO_OUT) -device ide-hd,drive=isodisk,bus=ide.0

QEMU_STORAGE_PC = \
	-drive if=none,id=disk0,format=raw,file=aurora.iso \
	-device ide-hd,drive=disk0,bus=ide.0,unit=0 \
	-drive if=none,id=cdrom0,format=raw,file=aurora.iso \
	-device ide-cd,drive=cdrom0,bus=ide.1,unit=0 \
	-drive if=none,id=testdisk,format=raw,file=tests/test_disk.img \
	-device ide-hd,drive=testdisk,bus=ide.1,unit=1

QEMU_STORAGE_Q35 = \
	-drive if=none,id=disk0,format=raw,file=aurora.iso \
	-device ide-hd,drive=disk0,bus=ide.0 \
	-drive if=none,id=testdisk,format=raw,file=tests/test_disk.img \
	-device ide-hd,drive=testdisk,bus=ide.1 \
	-drive if=none,id=cdrom0,format=raw,file=aurora.iso \
	-device ide-cd,drive=cdrom0,bus=ide.2

QEMU_FLAGS_Q35_AHCI = \
	-machine q35 \
	-device ahci,id=ahci \
	-drive if=none,id=disk0,format=raw,file=aurora.iso \
	-device ide-hd,drive=disk0,bus=ahci.0

# ---------------------------------------------------------------------------
# Networking de QEMU.
# ---------------------------------------------------------------------------
QEMU_NET_SLIRP = -nic user,model=e1000e
QEMU_NET_TAP   = -netdev tap,id=net0,ifname=tap0,script=no,downscript=no \
                 -device e1000e,netdev=net0

HOST_IFACE ?= eth0

TAP_IFACE      ?= tap0
TAP_HOST_IP    ?= 10.0.2.1
TAP_CIDR       ?= 24
TAP_DHCP_LOW   ?= 10.0.2.100
TAP_DHCP_HIGH  ?= 10.0.2.200
TAP_DHCP_LEASE ?= 12h
TAP_DNS        ?= 1.1.1.1

TAP_DNSMASQ_CONF   ?= /tmp/aurora-dnsmasq.conf
TAP_DNSMASQ_PID    ?= /tmp/aurora-dnsmasq.pid
TAP_DNSMASQ_LOG    ?= /tmp/aurora-dnsmasq.log
TAP_DNSMASQ_LEASES ?= /tmp/aurora-dnsmasq.leases
TAP_DNSMASQ_UNIT   ?= aurora-dnsmasq

TAP_SUBNET = $(shell echo $(TAP_HOST_IP) | awk -F. '{print $$1"."$$2"."$$3".0"}')/$(TAP_CIDR)

# ---------------------------------------------------------------------------
# TCG
# ---------------------------------------------------------------------------
run: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_NET_SLIRP) \
		$(QEMU_ACCEL) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		-serial stdio

run-debug: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_NET_SLIRP) \
		$(QEMU_FLAGS_DEBUG) \
		-cpu max \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		-serial file:serial.log

run-smp: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_NET_SLIRP) \
		$(QEMU_ACCEL) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		-serial stdio

run-smp-debug: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_NET_SLIRP) \
		$(QEMU_FLAGS_DEBUG) \
		-cpu max \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		-serial file:serial.log
	@echo ""
	@echo "=== Trampoline (debug.log) ==="
	@cat debug.log 2>/dev/null || echo "(vacío)"
	@echo ""
	@echo "=== Últimas líneas de serial.log ==="
	@tail -40 serial.log 2>/dev/null || echo "(vacío)"

# ---------------------------------------------------------------------------
# KVM
# ---------------------------------------------------------------------------
run-smp-kvm: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_NET_SLIRP) \
		$(QEMU_FLAGS_KVM) \
		-smp 8 \
		-cdrom $(ISO_OUT) \
		-serial stdio

run-smp-kvm-debug: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_NET_SLIRP) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_FLAGS_DEBUG) \
		-smp 8 \
		-cdrom $(ISO_OUT) \
		-serial file:serial.log
	@echo ""
	@echo "=== Trampoline (debug.log) ==="
	@cat debug.log 2>/dev/null || echo "(vacío)"
	@echo ""
	@echo "=== Últimas líneas de serial.log ==="
	@tail -60 serial.log 2>/dev/null || echo "(vacío)"

run-smp-kvm-ahci: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-drive if=none,id=testdisk,format=raw,file=tests/test_disk.img \
		-device ahci,id=ahci \
		-device ide-hd,drive=testdisk,bus=ahci.0 \
		-serial stdio

run-smp-kvm-ahci-debug: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_FLAGS_DEBUG) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-drive if=none,id=testdisk,format=raw,file=tests/test_disk.img \
		-device ahci,id=ahci \
		-device ide-hd,drive=testdisk,bus=ahci.0 \
		-serial file:serial.log
	@echo ""
	@echo "=== Trampoline (debug.log) ==="
	@cat debug.log 2>/dev/null || echo "(vacío)"
	@echo ""
	@echo "=== Últimas líneas de serial.log ==="
	@tail -80 serial.log 2>/dev/null || echo "(vacío)"

# ---------------------------------------------------------------------------
# xHCI (USB 3.x) + teclado + ratón.
#
# qemu-xhci expone un controlador xHCI real en un slot PCI propio. Los dos
# USB devices van a puertos fijos (1 y 2) para que el log sea determinista:
#
#   port 1 -> usb-kbd   (HID class 0x03, subclass 0x01, proto 0x01)
#   port 2 -> usb-mouse (HID class 0x03, subclass 0x01, proto 0x02)
#
# Fase 1 (bring-up): busca en el log
#   [xHCI] detectado en ...
#   [xHCI] ver=0110 CAPLEN=0x40 slots=... ports=...
#   [xHCI] inicializado
#   [TEST] PASS xhci: no-op command
#   [xHCI] port 1: PORTSC=0x... CCS=1 ...
#   [xHCI] port 2: PORTSC=0x... CCS=1 ...
#
# Fase 2 (HID): los reports de teclado y ratón llegarán al compositor.
#
# Fase 3 (hubs): añade `-device usb-hub,...` (ver comentario más abajo).
# Fase 4 (storage): añade `-device usb-storage,...` (idem).
# ---------------------------------------------------------------------------
run-smp-kvm-xhci: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0,port=1 \
		-device usb-mouse,bus=xhci.0,port=2 \
		-serial stdio

run-smp-kvm-xhci-debug: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_FLAGS_DEBUG) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0,port=1 \
		-device usb-mouse,bus=xhci.0,port=2 \
		-serial file:serial.log
	@echo ""
	@echo "=== Trampoline (debug.log) ==="
	@cat debug.log 2>/dev/null || echo "(vacío)"
	@echo ""
	@echo "=== Últimas líneas de serial.log (xHCI) ==="
	@grep -E '\[xHCI|\[USB|usb:' serial.log 2>/dev/null | tail -80 || tail -80 serial.log 2>/dev/null || echo "(vacío)"
	
run-smp-kvm-xhci-storage: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0 \
		-device usb-mouse,bus=xhci.0 \
		-drive if=none,id=usbstick,format=raw,file=tests/test_disk.img \
		-device usb-storage,drive=usbstick,bus=xhci.0 \
		-serial stdio

run-smp-kvm-xhci-storage-debug: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_FLAGS_DEBUG) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0 \
		-device usb-mouse,bus=xhci.0 \
		-drive if=none,id=usbstick,format=raw,file=tests/test_disk.img \
		-device usb-storage,drive=usbstick,bus=xhci.0 \
		-serial file:serial.log
	@echo ""
	@echo "=== Últimas líneas de serial.log (USB) ==="
	@grep -E '\[xHCI|\[USB|\[BLK|\[FAT32' serial.log 2>/dev/null | tail -100 || tail -100 serial.log 2>/dev/null || echo "(vacío)"

run-smp-kvm-xhci-cd: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0 \
		-device usb-mouse,bus=xhci.0 \
		-drive if=none,id=usbcd,format=raw,media=cdrom,file=$(ISO_OUT),readonly=on \
		-device usb-storage,drive=usbcd,bus=xhci.0 \
		-serial stdio

run-smp-kvm-xhci-hub: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-device qemu-xhci,id=xhci \
		-device usb-hub,bus=xhci.0,port=1 \
		-device usb-kbd,bus=xhci.0,port=1.1 \
		-device usb-mouse,bus=xhci.0,port=1.2 \
		-drive if=none,id=usbstick,format=raw,file=tests/test_disk.img \
		-device usb-storage,drive=usbstick,bus=xhci.0,port=2 \
		-serial stdio

run-smp-kvm-xhci-hub-debug: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_FLAGS_DEBUG) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-device qemu-xhci,id=xhci \
		-device usb-hub,bus=xhci.0,port=1 \
		-device usb-kbd,bus=xhci.0,port=1.1 \
		-device usb-mouse,bus=xhci.0,port=1.2 \
		-drive if=none,id=usbstick,format=raw,file=tests/test_disk.img \
		-device usb-storage,drive=usbstick,bus=xhci.0,port=2 \
		-serial file:serial.log
	@echo ""
	@grep -E '\[xHCI|\[USB|\[HUB|\[BLK' serial.log | tail -80
	
run-smp-kvm-xhci-uas: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0 \
		-device usb-mouse,bus=xhci.0 \
		-drive if=none,id=usbstick,format=raw,file=tests/test_disk.img \
		-device usb-uas,id=uas,bus=xhci.0 \
		-device scsi-hd,bus=uas.0,scsi-id=0,lun=0,drive=usbstick \
		-serial stdio

run-kvm-ahci: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-drive if=none,id=testdisk,format=raw,file=tests/test_disk.img \
		-device ahci,id=ahci \
		-device ide-hd,drive=testdisk,bus=ahci.0 \
		-serial stdio

run-smp-kvm-ahci-3disk: iso tests/test_disk.img tests/extra_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-drive if=none,id=testdisk,format=raw,file=tests/test_disk.img \
		-drive if=none,id=extradisk,format=raw,file=tests/extra_disk.img \
		-device ahci,id=ahci \
		-device ide-hd,drive=testdisk,bus=ahci.0 \
		-device ide-hd,drive=extradisk,bus=ahci.1 \
		-serial stdio

run-smp-kvm-ahci-tap: iso tests/test_disk.img
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		-machine q35 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_TAP) \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		$(QEMU_ISO_DISK) \
		-drive if=none,id=testdisk,format=raw,file=tests/test_disk.img \
		-device ahci,id=ahci \
		-device ide-hd,drive=testdisk,bus=ahci.0 \
		-serial stdio

# ---------------------------------------------------------------------------
# ISO como USB (isohybrid check).
# ---------------------------------------------------------------------------
run-iso-as-usb: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_FLAGS_KVM) \
		$(QEMU_NET_SLIRP) \
		-smp 4 \
		-device qemu-xhci,id=xhci \
		-drive if=none,id=usbstick,format=raw,file=$(ISO_OUT) \
		-device usb-storage,drive=usbstick,bus=xhci.0 \
		-serial stdio

run-iso-tcg: iso
	cp /usr/share/OVMF/OVMF_VARS_4M.fd OVMF_VARS.fd 2>/dev/null || true
	qemu-system-x86_64 \
		$(QEMU_FLAGS_COMMON) \
		$(QEMU_NET_SLIRP) \
		-cpu max \
		-smp 4 \
		-cdrom $(ISO_OUT) \
		-serial stdio

# Alias: run-iso == run-smp-kvm.
run-iso: run-smp-kvm

# ===========================================================================
# BIOS (SeaBIOS por defecto, sin OVMF)
# ===========================================================================
QEMU_FLAGS_BIOS = -m $(QEMU_MEM) -no-reboot -no-shutdown

run-bios: iso
	qemu-system-x86_64 \
		$(QEMU_FLAGS_BIOS) \
		$(QEMU_NET_SLIRP) \
		-cpu host \
		-smp 2 \
		-cdrom $(ISO_OUT) \
		-serial stdio \
		-enable-kvm

run-bios-debug: iso
	qemu-system-x86_64 \
		$(QEMU_FLAGS_BIOS) \
		$(QEMU_NET_SLIRP) \
		-cpu host \
		-smp 2 \
		-cdrom $(ISO_OUT) \
		-serial file:serial.log \
		-s -S \
		-enable-kvm

# ---------------------------------------------------------------------------
# Prueba del ISO como si fuera un USB conectado (para testear el MBR/BIOS)
# ---------------------------------------------------------------------------
run-bios-usb: iso
	qemu-system-x86_64 -m $(QEMU_MEM) -no-reboot -no-shutdown \
	    -nic user,model=e1000e -cpu max -smp 2 \
	    -drive if=none,id=usbstick,format=raw,file=$(ISO_OUT) \
	    -device qemu-xhci,id=xhci \
	    -device usb-storage,drive=usbstick,bus=xhci.0 \
	    -serial stdio \
		-enable-kvm

# ===========================================================================
# TAP setup / teardown / status
# ===========================================================================

tap-setup:
	@echo "[tap] === Configurando red privada $(TAP_SUBNET) en $(TAP_IFACE) ==="
	@if ! command -v dnsmasq >/dev/null 2>&1; then \
		echo "[tap] ERROR: dnsmasq no está instalado."; \
		echo "[tap]        sudo apt install dnsmasq"; \
		exit 1; \
	fi
	@if ! command -v systemd-run >/dev/null 2>&1; then \
		echo "[tap] ERROR: systemd-run no está disponible."; \
		exit 1; \
	fi

	-@ip link show $(TAP_IFACE) >/dev/null 2>&1 || \
		sudo ip tuntap add dev $(TAP_IFACE) mode tap user $$(id -u -n)
	sudo ip link set $(TAP_IFACE) up
	sudo ip addr flush dev $(TAP_IFACE) 2>/dev/null || true
	sudo ip addr add $(TAP_HOST_IP)/$(TAP_CIDR) dev $(TAP_IFACE)
	@echo "[tap] $(TAP_IFACE) arriba: $(TAP_HOST_IP)/$(TAP_CIDR)"

	sudo sysctl -qw net.ipv4.ip_forward=1

	sudo iptables -t nat -C POSTROUTING -s $(TAP_SUBNET) -o $(HOST_IFACE) -j MASQUERADE 2>/dev/null || \
		sudo iptables -t nat -A POSTROUTING -s $(TAP_SUBNET) -o $(HOST_IFACE) -j MASQUERADE
	sudo iptables -C FORWARD -i $(TAP_IFACE) -o $(HOST_IFACE) -j ACCEPT 2>/dev/null || \
		sudo iptables -A FORWARD -i $(TAP_IFACE) -o $(HOST_IFACE) -j ACCEPT
	sudo iptables -C FORWARD -i $(HOST_IFACE) -o $(TAP_IFACE) -m state --state RELATED,ESTABLISHED -j ACCEPT 2>/dev/null || \
		sudo iptables -A FORWARD -i $(HOST_IFACE) -o $(TAP_IFACE) -m state --state RELATED,ESTABLISHED -j ACCEPT
	@echo "[tap] NAT: $(TAP_SUBNET) → $(HOST_IFACE) (MASQUERADE)"

	@echo "[tap] generando $(TAP_DNSMASQ_CONF)"
	@printf '%s\n' \
		"# Generado por make tap-setup. No editar a mano." \
		"interface=$(TAP_IFACE)" \
		"bind-interfaces" \
		"except-interface=lo" \
		"port=0" \
		"no-resolv" \
		"dhcp-range=$(TAP_DHCP_LOW),$(TAP_DHCP_HIGH),$(TAP_DHCP_LEASE)" \
		"dhcp-option=3,$(TAP_HOST_IP)" \
		"dhcp-option=6,$(TAP_DNS)" \
		"dhcp-leasefile=$(TAP_DNSMASQ_LEASES)" \
		"log-dhcp" \
		> $(TAP_DNSMASQ_CONF)

	-sudo systemctl stop $(TAP_DNSMASQ_UNIT) 2>/dev/null || true
	-sudo systemctl reset-failed $(TAP_DNSMASQ_UNIT) 2>/dev/null || true
	-sudo rm -f $(TAP_DNSMASQ_PID) $(TAP_DNSMASQ_LOG) $(TAP_DNSMASQ_LEASES) 2>/dev/null || true

	@echo "[tap] arrancando dnsmasq (unit systemd: $(TAP_DNSMASQ_UNIT))"
	sudo systemd-run --unit=$(TAP_DNSMASQ_UNIT) \
		--description="Aurora DHCP/DNS on $(TAP_IFACE)" \
		--property=Type=forking \
		--property=PIDFile=$(TAP_DNSMASQ_PID) \
		--property=Restart=on-failure \
		/usr/sbin/dnsmasq \
			--conf-file=$(TAP_DNSMASQ_CONF) \
			--pid-file=$(TAP_DNSMASQ_PID) \
			--log-facility=$(TAP_DNSMASQ_LOG)
	@sleep 1.0

	@if ! systemctl is-active --quiet $(TAP_DNSMASQ_UNIT); then \
		echo "[tap] ERROR: $(TAP_DNSMASQ_UNIT) no está activo"; \
		sudo journalctl -u $(TAP_DNSMASQ_UNIT) -n 30 --no-pager; \
		exit 1; \
	fi
	@PID=$$(systemctl show -p MainPID --value $(TAP_DNSMASQ_UNIT)); \
	echo "[tap] dnsmasq arriba: unit=$(TAP_DNSMASQ_UNIT) pid=$$PID"

	@echo "[tap] DHCP: $(TAP_DHCP_LOW) - $(TAP_DHCP_HIGH) (lease $(TAP_DHCP_LEASE))"
	@echo "[tap] GW:   $(TAP_HOST_IP)"
	@echo "[tap] DNS:  $(TAP_DNS)"
	@echo "[tap] listo. Siguiente: make run-smp-kvm-ahci-tap"

tap-teardown:
	@echo "[tap] === Parando red privada ==="
	@echo "[tap] parando $(TAP_DNSMASQ_UNIT)"
	-sudo systemctl stop $(TAP_DNSMASQ_UNIT) 2>/dev/null || true
	-sudo systemctl reset-failed $(TAP_DNSMASQ_UNIT) 2>/dev/null || true
	-sudo rm -f $(TAP_DNSMASQ_PID) $(TAP_DNSMASQ_LOG) $(TAP_DNSMASQ_CONF) \
	             $(TAP_DNSMASQ_LEASES) 2>/dev/null || true

	-sudo iptables -t nat -D POSTROUTING -s $(TAP_SUBNET) -o $(HOST_IFACE) -j MASQUERADE 2>/dev/null || true
	-sudo iptables -D FORWARD -i $(TAP_IFACE) -o $(HOST_IFACE) -j ACCEPT 2>/dev/null || true
	-sudo iptables -D FORWARD -i $(HOST_IFACE) -o $(TAP_IFACE) -m state --state RELATED,ESTABLISHED -j ACCEPT 2>/dev/null || true

	-sudo ip link set $(TAP_IFACE) down 2>/dev/null || true
	-sudo ip tuntap del dev $(TAP_IFACE) mode tap 2>/dev/null || true
	@echo "[tap] $(TAP_IFACE) eliminado."

tap-status:
	@echo "=== $(TAP_IFACE) ==="
	@ip addr show $(TAP_IFACE) 2>/dev/null || echo "  (no existe. Ejecuta: make tap-setup)"
	@echo ""
	@echo "=== dnsmasq (unit systemd $(TAP_DNSMASQ_UNIT)) ==="
	@if systemctl is-active --quiet $(TAP_DNSMASQ_UNIT) 2>/dev/null; then \
		PID=$$(systemctl show -p MainPID --value $(TAP_DNSMASQ_UNIT)); \
		echo "  activo: MainPID=$$PID"; \
		systemctl status $(TAP_DNSMASQ_UNIT) --no-pager -n 3 2>/dev/null | sed 's/^/    /'; \
	else \
		echo "  inactivo"; \
		echo "  últimas líneas del journal:"; \
		sudo journalctl -u $(TAP_DNSMASQ_UNIT) -n 10 --no-pager 2>/dev/null | sed 's/^/    /' || true; \
	fi
	@echo ""
	@echo "=== iptables NAT ==="
	@sudo iptables -t nat -L POSTROUTING -n -v 2>/dev/null | grep -E "$(TAP_SUBNET)|Chain" || echo "  (sin reglas para $(TAP_SUBNET))"
	@echo ""
	@echo "=== iptables FORWARD ==="
	@sudo iptables -L FORWARD -n -v 2>/dev/null | grep "$(TAP_IFACE)" || echo "  (sin reglas para $(TAP_IFACE))"
	@echo ""
	@echo "=== leases activos ==="
	@sudo cat $(TAP_DNSMASQ_LEASES) 2>/dev/null || echo "  (ninguno)"
	@echo ""
	@echo "=== últimas líneas del log dnsmasq ==="
	@sudo tail -20 $(TAP_DNSMASQ_LOG) 2>/dev/null || echo "  (sin log)"


# ===========================================================================
# [BUILD DINÁMICO] Descubrimiento de drivers (.aur y .kur)
# ===========================================================================

HOST_CC    ?= gcc
# Sin cross-compiler x86_64-elf-gcc se usa el gcc del host (x86_64 ELF): vale
# para codigo freestanding; solo hay que desactivar CET.
KUR_CC     ?= $(shell command -v x86_64-elf-gcc >/dev/null 2>&1 && echo x86_64-elf-gcc || echo gcc)
AUR_CC     ?= gcc
ifeq ($(KUR_CC),gcc)
KUR_HOSTFLAGS = -fcf-protection=none
endif

KUR_CFLAGS  = $(KUR_HOSTFLAGS) -ffreestanding -O2 -mcmodel=kernel -mno-red-zone \
              -fno-stack-protector -fno-pic -fno-pie -fno-common \
              -fno-asynchronous-unwind-tables -I. -Ikernel

AUR_DIRS := $(patsubst %/config.mk,%,$(wildcard drivers/aur/*/config.mk))
KUR_DIRS := $(patsubst %/config.mk,%,$(wildcard drivers/kur/*/config.mk))

AUR_TARGETS :=
KUR_TARGETS :=

define AUR_TEMPLATE
_AUR_CAPS_$(notdir $(1)) := $(strip $(shell grep -m1 '^AUR_CAPS' $(1)/config.mk | cut -d= -f2-))
_AUR_ARGS_$(notdir $(1)) := $(strip $(shell grep -m1 '^AUR_ARGS' $(1)/config.mk | cut -d= -f2-))

$(1)/$(notdir $(1)).elf: $(wildcard $(1)/*.c)
	@echo "[AUR-CC] $(notdir $(1))"
	@$(AUR_CC) -std=gnu11 -O2 -fno-stack-protector -o $$@ $$^

$(1)/$(notdir $(1)).aur: $(1)/$(notdir $(1)).elf $(1)/config.mk tools/aurbuild
	@echo "[AURBUILD] $(notdir $(1))"
	@./tools/aurbuild --name=$(notdir $(1)) --caps=$$(_AUR_CAPS_$(notdir $(1))) $$(_AUR_ARGS_$(notdir $(1))) $$< $$@

install-aur-$(notdir $(1)): $(1)/$(notdir $(1)).aur
	@mkdir -p sysroot/usr/lib/aur
	@cp -f $$< sysroot/usr/lib/aur/$(notdir $(1)).aur
	@chmod +x sysroot/usr/lib/aur/$(notdir $(1)).aur

AUR_TARGETS += install-aur-$(notdir $(1))
endef

define KUR_TEMPLATE
_KUR_HASH_$(notdir $(1)) := $(strip $(shell grep -m1 '^KUR_HASH' $(1)/config.mk | cut -d= -f2-))

$(1)/$(notdir $(1)).o: $(wildcard $(1)/*.c)
	@echo "[KUR-CC] $(notdir $(1))"
	@$(KUR_CC) $(KUR_CFLAGS) -c $$^ -o $$@

$(1)/$(notdir $(1)).kur: $(1)/$(notdir $(1)).o $(1)/config.mk tools/kurbuild
	@echo "[KURBUILD] $(notdir $(1))"
	@./tools/kurbuild $$(_KUR_HASH_$(notdir $(1))) $$< $$@

install-kur-$(notdir $(1)): $(1)/$(notdir $(1)).kur
	@mkdir -p sysroot/lib/modules
	@cp -f $$< sysroot/lib/modules/$(notdir $(1)).kur

KUR_TARGETS += install-kur-$(notdir $(1))
endef

$(foreach dir,$(AUR_DIRS),$(eval $(call AUR_TEMPLATE,$(dir))))
$(foreach dir,$(KUR_DIRS),$(eval $(call KUR_TEMPLATE,$(dir))))

# ---------------------------------------------------------------------------
# Herramientas Host
# ---------------------------------------------------------------------------
tools/kurbuild: tools/kurbuild.c kernel/sha256.c kernel/sha256.h
	@$(HOST_CC) -O2 -Wall -Wextra -iquote kernel -o $@ tools/kurbuild.c kernel/sha256.c

tools/aurbuild: tools/aurbuild.c
	@$(HOST_CC) -O2 -Wall -Wextra -o $@ $<

# Árbol /lib/modules/<release>/ para kmod (modprobe/rmmod/lsmod), con los
# .kur como <modulo>.ko y los índices generados por depmod.
KERNEL_RELEASE ?= 0.1.0

.PHONY: kmod-tree
kmod-tree: $(KUR_TARGETS)
	@bash scripts/mk-kmod-tree.sh sysroot $(KERNEL_RELEASE) drivers/kur

.PHONY: drivers
# LinuxKPI: capa de compatibilidad con drivers de Linux y sus .kur de prueba
# (/lib/modules/linuxkpi/). Ver Plan_LinuxKPI.md.
include kernel/linuxkpi/linuxkpi.mk

drivers: | env
drivers: tools/kurbuild tools/aurbuild $(KUR_TARGETS) $(AUR_TARGETS) kmod-tree linuxkpi

# ===========================================================================
# Clean
# ===========================================================================
clean:
	$(MAKE) -C bootloader/efi clean
	$(MAKE) -C bootloader/bios clean
	$(MAKE) -C kernel clean
	$(MAKE) -C user clean
	@if [ -f user/glibc/Makefile ]; then $(MAKE) -C user/glibc clean; fi
	rm -rf sysroot kernel/initrd.tar esp
	rm -rf build/efi.img build/iso_root build/mbr_part.bin
	rm -f aurora.iso
	rm -f serial.log debug.log qemu_debug.log 
	rm -f tools/aurbuild

# Paquete de actualizacion para aurora-update (canal dev). Tras `make iso`:
#   make update-bundle && cd build/update && python3 -m http.server 8000
# La primera vez: scripts/mk-update-bundle.sh --genkey (y commit de installer/update-dev.pub).
.PHONY: update-bundle
update-bundle:
	scripts/mk-update-bundle.sh --sysroot sysroot --out build/update \
		$(if $(wildcard $(KERNEL_ELF)),--kernel $(KERNEL_ELF)) \
		$(if $(wildcard $(BOOT_INITRD)),--initrd $(BOOT_INITRD)) \
		$(if $(wildcard $(BOOTX64_EFI)),--loader $(BOOTX64_EFI)) \
		$(if $(wildcard bootloader/bios/stage2.bin),--loader-bios bootloader/bios/stage2.bin)
