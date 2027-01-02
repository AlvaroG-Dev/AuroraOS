# user/glibc/Makefile — Userland POSIX/GUI de AuroraOS, estatico contra glibc 2.39
# (la misma que lleva la ISO en libs/glibc).
#
# Compilador: scripts/glibc-cc.sh (GLIBC_CC=... lo fuerza; ver ese script). Los
# binarios ya no se versionan: se compilan aqui (tambien dentro de AuroraOS con
# su gcc nativo) y `install` los copia a sysroot/usr/bin.

GLIBC_CC ?= $(shell ../../scripts/glibc-cc.sh)
SYSDIR   := ../../sysroot/usr/bin

# Kali/Debian con gcc >= 14 convierte en error varios avisos de C antiguo: se dejan como aviso.
GLIBC_WNOERR := -Wno-error=implicit-function-declaration -Wno-error=int-conversion \
                -Wno-error=incompatible-pointer-types -Wno-error=implicit-int
GLIBC_CFLAGS := $(GLIBC_WNOERR) -static -no-pie -Os -fno-stack-protector -U_FORTIFY_SOURCE \
                -ffunction-sections -fdata-sections \
                -Wl,--gc-sections -pthread
# Las apps con graficos/imagenes usan libm; aurora-installer usa crypt().
GLIBC_LIBS   := -lm -lcrypt

# Auto-detecta apps/<name>/main.c
GLIBC_APPS := $(patsubst apps/%/main.c,%,$(wildcard apps/*/main.c))

# El paso de instalación es independiente de la compilación: aunque el
# binario ya exista y make no tenga que recompilarlo, siempre debe copiarse
# al sysroot que posteriormente se empaqueta en initrd.tar.
all: $(GLIBC_APPS) install

install: $(GLIBC_APPS)
	@mkdir -p $(SYSDIR)
	@for app in $(GLIBC_APPS); do \
		cp -f $$app $(SYSDIR)/$$app; \
	done
	@if [ -x aurora-vm ]; then mkdir -p $(SYSDIR)/../libexec/aurora && cp -f aurora-vm $(SYSDIR)/../libexec/aurora/aurora-vm; fi
	@mkdir -p $(SYSDIR)/../share/aurora/vm && cp -f ../../third_party/seabios/bios.bin ../../third_party/seabios/vgabios.bin $(SYSDIR)/../share/aurora/vm/
	@for app in $(GLIBC_APPS); do \
		file $(SYSDIR)/$$app | sed 's/^/  /'; \
	done

# Cada app lleva la nota .note.aurora (aurora-note.c): aurora-run la reconoce
# como app nativa de Aurora y no como app Linux.
# Las cabeceras comunes (aurora_ui.h...) también obligan a recompilar.
APP_DEPS := $(wildcard ../lib/*.h ../lib/*.c ../syscall.h apps/*/*.h)

# La terminal incluye su emulador (terminal.c): sin esto no se recompilaba.
terminal: apps/terminal/terminal.c

$(GLIBC_APPS): %: apps/%/main.c aurora-note.c $(APP_DEPS)
	@mkdir -p $(SYSDIR)
	$(GLIBC_CC) $(GLIBC_CFLAGS) -o $@ $< aurora-note.c -Wl,-u,aurora_app_note $(GLIBC_LIBS)

clean:
	rm -f $(GLIBC_APPS)
	rm -f $(addprefix $(SYSDIR)/,$(GLIBC_APPS))

.PHONY: all install clean
