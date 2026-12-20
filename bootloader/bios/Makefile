# bootloader/bios/Makefile
AS       = nasm
CC       = gcc
LD       = ld
OBJCOPY  = objcopy

CFLAGS_32 = -m32 -march=i686 -mtune=generic \
            -ffreestanding -fno-stack-protector \
            -fno-pic -fno-pie -fno-asynchronous-unwind-tables \
            -fno-builtin -fno-omit-frame-pointer \
            -Wall -Wextra -Os -g -gdwarf-4 \
            -I. -I../include \
            -fno-strict-aliasing -Wno-unused-parameter \
            -Wno-array-bounds -Wno-int-to-pointer-cast \
            -Wno-pointer-to-int-cast -Wno-overflow

LDFLAGS_32 = -m elf_i386 -T stage2_ld.ld --build-id=none \
             -nostdlib --no-undefined

OBJS = stage2.o int13_asm.o \
       bios_main.o string.o int13.o e820.o vbe.o vbe_asm.o \
       iso9660.o fat16.o elf_min.o paging.o bump.o config.o trampoline.o splash.o menu.o slots.o

# Dos variantes de stage2:
#  - stage2.bin     : completa, con el menu de arranque grafico (disco instalado;
#                     el instalador la copia a la ESP, hasta 60 KB).
#  - stage2-iso.bin : sin menu grafico (la ISO no muestra menu); debe caber en
#                     31,5 KB para no pisar el descriptor ISO9660 del sector 16.
OBJS_ISO    = $(patsubst slots.o,slots_iso.o,$(patsubst menu.o,menu_iso.o,$(OBJS)))
TARGET      = bios.img
STAGE1      = stage1.bin
STAGE1_MBR  = stage1_mbr.bin
STAGE2      = stage2.bin
STAGE2_ELF  = stage2.elf
STAGE2_ISO  = stage2-iso.bin
STAGE2_ISO_ELF = stage2-iso.elf
STAGE2_SECTORS ?= 128

.PHONY: all clean

all: $(TARGET) $(STAGE1_MBR) $(STAGE2) $(STAGE2_ISO)

$(TARGET): $(STAGE1) $(STAGE2_ISO)
	cat $(STAGE1) $(STAGE2_ISO) > $@
	truncate -s 65536 $@
	@echo "  [bios] $(TARGET) listo:"
	@ls -l $@

$(STAGE1): stage1.asm
	$(AS) -f bin $< -o $@
	@if [ $$(stat -c%s $@) -ne 512 ]; then \
		echo "  [bios] ERROR: stage1.bin != 512 bytes"; exit 1; \
	fi

$(STAGE1_MBR): stage1_mbr.asm $(STAGE2) $(STAGE2_ISO)
	@SIZE=$$(stat -c%s $(STAGE2)); \
	 MAX=$$(( $(STAGE2_SECTORS) * 512 )); \
	 if [ $$SIZE -gt $$MAX ]; then \
	     echo "  [bios] ERROR: stage2.bin ($$SIZE B) > STAGE2_SECTORS*512 ($$MAX B)"; \
	     echo "  [bios]        sube STAGE2_SECTORS en bootloader/bios/Makefile"; \
	     exit 1; \
	 fi; \
	 ISOSIZE=$$(stat -c%s $(STAGE2_ISO)); \
	 if [ $$ISOSIZE -gt 32256 ]; then \
	     echo "  [bios] ERROR: stage2-iso.bin ($$ISOSIZE B) > 32256 B: en la ISO hibrida pisaria el descriptor ISO9660 (sector 16)"; \
	     exit 1; \
	 fi; \
	 if [ $$SIZE -gt 61440 ]; then \
	     echo "  [bios] ERROR: stage2.bin ($$SIZE B) > 61440 B: el instalador solo admite 120 sectores"; \
	     exit 1; \
	 fi; \
	 echo "  [bios] stage1_mbr: stage2=$$SIZE B, capacidad=$$MAX B"
	$(AS) -D STAGE2_SECTORS=$(STAGE2_SECTORS) -f bin $< -o $@
	@if [ $$(stat -c%s $@) -ne 512 ]; then \
		echo "  [bios] ERROR: stage1_mbr.bin != 512 bytes"; exit 1; \
	fi

$(STAGE2_ELF): $(OBJS) stage2_ld.ld
	$(LD) $(LDFLAGS_32) -o $@ $(OBJS)

$(STAGE2): $(STAGE2_ELF)
	$(OBJCOPY) -O binary $< $@

$(STAGE2_ISO_ELF): $(OBJS_ISO) stage2_ld.ld
	$(LD) $(LDFLAGS_32) -o $@ $(OBJS_ISO)

$(STAGE2_ISO): $(STAGE2_ISO_ELF)
	$(OBJCOPY) -O binary $< $@

menu_iso.o: menu.c $(wildcard ../common/*.h) bios.h
	$(CC) $(CFLAGS_32) -DBIOS_NO_GFXMENU -c $< -o $@

slots_iso.o: slots.c slots.h bios.h
	$(CC) $(CFLAGS_32) -DBIOS_NO_GFXMENU -c $< -o $@

%.o: %.asm
	$(AS) -f elf32 -g -F dwarf $< -o $@

menu.o: menu.c $(wildcard ../common/*.h) bios.h
	$(CC) $(CFLAGS_32) -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS_32) -c $< -o $@

clean:
	rm -f $(OBJS) menu_iso.o slots_iso.o $(STAGE2_ISO) $(STAGE2_ISO_ELF) $(STAGE1) $(STAGE1_MBR) $(STAGE2) $(STAGE2_ELF) $(TARGET)