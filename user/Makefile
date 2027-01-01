# user/Makefile — Userland nativo (Aurora ABI).
#
# Solo compila las apps que siguen en user/apps/. Las que se han movido
# a user/glibc/apps/ se detectan por ausencia de apps/<name>/main.c y se
# saltan automáticamente.

AS = nasm

CROSS := $(shell which x86_64-elf-gcc 2>/dev/null)
ifeq ($(CROSS),)
    CC = gcc
    CFLAGS_FREESTANDING_PIC = -fno-pic
else
    CC = x86_64-elf-gcc
    CFLAGS_FREESTANDING_PIC =
endif

CFLAGS_COMMON = -ffreestanding -O2 -Wall -Wextra -fno-exceptions \
                -fno-stack-protector -nostdlib -nostartfiles -nodefaultlibs \
                -I. -I./lib -mcmodel=small -m64 -fstack-clash-protection

CFLAGS = $(CFLAGS_COMMON) $(CFLAGS_FREESTANDING_PIC)

LD = $(CC)
LDFLAGS = -nostdlib -T link.ld -no-pie -m64 \
          -Wl,-z,max-page-size=0x1000,-z,common-page-size=0x1000,--build-id=none

SYSDIR := ../sysroot/usr/bin

NATIVE_ALL = hello calc filetest ipctest pftest waitpid_stress \
             mmap_race mmap_race_worker vma_overlap vma_isolation \
             vma_isolation_worker munmap_partial \
             elf_validation elf_permtest \
             sbrk_shrink_test sbrk_shrink calloc_overflow \
             shell ls cat echo touch wc head grep tee sort \
             segvtest segvtest_stack segvtest_nx segvtest_mmap_ro segvtest_kernel \
             win_blit_fault \
             mkdir rm cp pwd mv kill

CORE_APPS := $(foreach a,$(NATIVE_ALL),$(if $(wildcard apps/$a/main.c),$a))
CORE_APPS := $(filter-out shell,$(CORE_APPS))

STANDALONE_APPS = syscall_linux_test cred_test meta_test
SPECIAL_APPS = elf_rotest

APPS = $(CORE_APPS) $(STANDALONE_APPS) $(SPECIAL_APPS)

LIB_OBJS = crt0.o syscall.o \
           lib/string.o lib/malloc.o lib/file.o lib/ipc.o lib/process.o \
           lib/env.o

SHELL_LIBS = $(LIB_OBJS) lib/font_system.o

all: $(APPS) shell

crt0.o: crt0.asm
	$(AS) -f elf64 $< -o $@

syscall.o: syscall.c syscall.h
	$(CC) $(CFLAGS) -c $< -o $@

lib/%.o: lib/%.c
	$(CC) $(CFLAGS) -c $< -o $@

lib/font_system.o: lib/font_system.c lib/font_system.h lib/font_aa.h
	$(CC) $(CFLAGS) -c $< -o $@

lib/env.o: lib/env.c lib/env.h lib/string.h lib/malloc.h
	$(CC) $(CFLAGS) -c $< -o $@

$(CORE_APPS): %: apps/%/main.c $(LIB_OBJS)
	$(CC) $(CFLAGS) -c $< -o $@.o
	$(LD) -o $@ $(LIB_OBJS) $@.o $(LDFLAGS)
	@mkdir -p $(SYSDIR)
	cp $@ $(SYSDIR)/

shell: apps/shell/main.c $(SHELL_LIBS)
	$(CC) $(CFLAGS) -c $< -o $@.o
	$(LD) -o $@ $(SHELL_LIBS) $@.o $(LDFLAGS)
	@mkdir -p $(SYSDIR)
	cp $@ $(SYSDIR)/

meta_test: apps/meta_test/main.c
	$(CC) $(CFLAGS) -c $< -o $@.o
	$(LD) -o $@ $@.o $(LDFLAGS) -static
	@mkdir -p $(SYSDIR)
	cp $@ $(SYSDIR)/

cred_test: apps/cred_test/main.c
	$(CC) $(CFLAGS) -c $< -o $@.o
	$(LD) -o $@ $@.o $(LDFLAGS) -static
	@mkdir -p $(SYSDIR)
	cp $@ $(SYSDIR)/

syscall_linux_test: apps/syscall_linux_test/main.c
	$(CC) $(CFLAGS) -c $< -o $@.o
	$(LD) -o $@ $@.o $(LDFLAGS) -static
	@mkdir -p $(SYSDIR)
	cp $@ $(SYSDIR)/

elf_rotest: apps/elf_rotest/main.c apps/elf_rotest/link.ld $(LIB_OBJS)
	$(CC) $(CFLAGS) -c apps/elf_rotest/main.c -o $@.o
	$(LD) -o $@ $(LIB_OBJS) $@.o -T apps/elf_rotest/link.ld $(LDFLAGS)
	@mkdir -p $(SYSDIR)
	cp $@ $(SYSDIR)/

# Fuentes del kernel y de las apps a partir de los OTF/TTF (necesita Pillow).
FDIR := ../kernel/gfx/fonts
OTF  := ../precompiled/usr/share/fonts/opentype/inter
JBM  := ../kernel/gfx/pre-fonts-tmp
CONV := python3 ../kernel/gfx/convert-font.py
.PHONY: regen-font
regen-font: SHELL := /bin/bash
regen-font:
	$(CONV) $(OTF)/Inter-Regular.otf 12 font_inter_regular_12 > $(FDIR)/font_inter_regular12.h
	$(CONV) $(OTF)/Inter-Regular.otf 14 font_inter_regular_14 > $(FDIR)/font_inter_regular14.h
	$(CONV) $(OTF)/Inter-SemiBold.otf 14 font_inter_bold_14 > $(FDIR)/font_inter_bold14.h
	$(CONV) $(OTF)/Inter-Medium.otf 13 font_inter_medium_regular_13 > $(FDIR)/font_inter_medium13.h
	$(CONV) $(OTF)/Inter-Bold.otf 13 font_inter_bold_bold_13 > $(FDIR)/font_inter_bold13.h
	$(CONV) $(OTF)/Inter-Medium.otf 15 font_inter_medium_regular_15 > $(FDIR)/font_inter_medium15.h
	$(CONV) $(OTF)/Inter-Bold.otf 15 font_inter_bold_bold_15 > $(FDIR)/font_inter_bold15.h
	$(CONV) $(OTF)/Inter-SemiBold.otf 22 font_inter_semibold_bold_22 > $(FDIR)/font_inter_semibold22.h
	$(CONV) $(JBM)/JetBrainsMono-Regular.ttf 14 font_jetbrainsmono_regular_regular_14 --mono > $(FDIR)/font_jetbrains_regular14.h
	$(CONV) $(JBM)/JetBrainsMono-Bold.ttf 14 font_jetbrainsmono_bold_bold_14 --mono > $(FDIR)/font_jetbrains_bold14.h
	for f in Regular:13:regular_regular_13:interregular_13 Regular:15:regular_regular_15:interregular_15 \
	  SemiBold:15:semibold_regular_15:intersemibold_15 SemiBold:34:semibold_regular_34:intersemibold_34 \
	  SemiBold:48:semibold_regular_48:intersemibold_48; do IFS=: read -r peso tam nom fich <<< "$$f"; \
	  $(CONV) $(OTF)/Inter-$$peso.otf $$tam font_inter_$$nom | sed 's|"../font_aa.h"|"../../../../lib/font_aa.h"|' \
	    > glibc/apps/aurora-installer/fonts/$$fich.h; done
	@{ \
	  echo '// user/lib/font_system.c — GENERADO. No editar a mano.'; \
	  echo '// Regenerar con: make -C user regen-font'; \
	  echo '#include "font_system.h"'; \
	  cat $(FDIR)/font_jetbrains_regular14.h $(FDIR)/font_jetbrains_bold14.h \
	      $(FDIR)/font_inter_regular12.h $(FDIR)/font_inter_regular14.h \
	      $(FDIR)/font_inter_bold14.h $(FDIR)/font_inter_semibold22.h | \
	    grep -v '^#include "../font_aa.h"\|^#pragma once\|^// GENERADO'; \
	  echo 'const font_aa_t *font_system_mono(void) { return &font_jetbrainsmono_regular_regular_14; }'; \
	  echo 'const font_aa_t *font_system_mono_bold(void) { return &font_jetbrainsmono_bold_bold_14; }'; \
	  echo 'const font_aa_t *font_system_ui_small(void) { return &font_inter_regular_12; }'; \
	  echo 'const font_aa_t *font_system_ui(void) { return &font_inter_regular_14; }'; \
	  echo 'const font_aa_t *font_system_ui_bold(void) { return &font_inter_bold_14; }'; \
	  echo 'const font_aa_t *font_system_ui_title(void) { return &font_inter_semibold_bold_22; }'; \
	} > lib/font_system.c
	@echo "[font] lib/font_system.c regenerado"

clean:
	rm -f *.o lib/*.o
	rm -f $(APPS) shell
	rm -f $(addprefix $(SYSDIR)/,$(APPS)) $(SYSDIR)/shell

.PHONY: all clean regen-font