# kernel/Makefile
# Detecta automaticamente el toolchain disponible

AS      = nasm

CROSS := $(shell which x86_64-elf-gcc 2>/dev/null)
ifeq ($(CROSS),)
    CC = gcc
    CFLAGS = -ffreestanding -O2 -Wall -Wextra \
             -fno-exceptions -mno-red-zone \
             -mcmodel=kernel -fno-stack-protector \
             -fno-asynchronous-unwind-tables -fno-pic \
             -nostdlib -nostartfiles -nodefaultlibs -I. \
             -fno-omit-frame-pointer -g -O2 -fno-strict-aliasing \
             -fno-delete-null-pointer-checks -fno-tree-loop-distribute-patterns \
             -fno-toplevel-reorder \
             -march=x86-64 -mtune=generic \
             -mno-avx -mno-avx2 -mno-avx512f \
             -Wno-unused-parameter -Wframe-larger-than=2048
else
    CC = x86_64-elf-gcc
    CFLAGS = -ffreestanding -O2 -Wall -Wextra \
             -fno-exceptions -mno-red-zone -mcmodel=kernel \
             -fno-stack-protector -I. \
             -fno-omit-frame-pointer -g -O2 -fno-strict-aliasing \
             -fno-delete-null-pointer-checks -fno-tree-loop-distribute-patterns \
             -fno-toplevel-reorder \
             -march=x86-64 -mtune=generic \
             -mno-avx -mno-avx2 -mno-avx512f \
             -Wno-unused-parameter -Wframe-larger-than=2048
endif

# Backend de /dev/dri: auto (por omision; el driver de Linux, si hay y sondea,
# releva al nativo) o native (los modulos DRM de LinuxKPI no se cargan).
# Cambiarlo exige `make clean` de kernel/lkpi_boot.o.
DRM_BACKEND ?= auto
ifeq ($(DRM_BACKEND),native)
    CFLAGS += -DDRM_BACKEND_NATIVE=1
endif

LD      = $(CC)
LDFLAGS = -nostdlib -T linker.ld -no-pie -Wl,--build-id=none

OBJS = boot.o isr_stubs.o switch.o syscall.o syscall_entry.o main.o string.o serial.o plog.o gdt.o idt.o paging.o pmm.o \
        buddy.o spinlock.o heap.o slab.o sched.o ktime.o ktimer.o ps2.o rtc.o tarfs.o vfs.o ipc.o bmp.o pci.o cpu.o simd.o boot_console.o\
        process.o elf.o klog.o pf.o vma.o panic.o driver.o input.o wait.o mutex.o tty.o test.o acpi.o apic.o time.o block.o blkcow.o ata_pio.o \
        ata_common.o atapi.o ata_dma.o ahci.o nvme.o completion.o part.o fat32.o bcache.o fsprobe.o bootdev.o ext2.o pipe.o pty.o fuse.o gfx/gfx.o gfx/window.o \
        ipi.o gfx/compositor.o gfx/taskbar.o gfx/font_aa.o gfx/font_manager.o gfx/winsrv.o gfx/gfx_filter.o iso9660.o \
        uaccess.o uaccess_asm.o uaccess_faults.o signal.o procfs.o futex.o swap.o sysctl.o epoll.o signalfd.o unix_socket.o devtmpfs.o evdev.o vmx.o drm/drm_core.o drm/drm_dumb.o drm/drm_prime.o drm/drm_syncobj.o display_edid.o rseq.o firmware.o drm/drm_sysfs.o drm/drm_linux_scanout.o lkpi_boot.o iommu.o vt.o sysfs_dyn.o procfs_dyn.o cmdline.o nl_uevent.o timerfd.o ptimer.o pidfd_inotify.o \
        memfd.o sysvshm.o sysvipc.o sysfs.o tests/pmm_stress.o tests/kernel_tests.o smp_trampoline.o smp_boot.o vdso.o vdso_blob.o tmpfs.o \
		net/skb.o net/netif.o net/checksum.o net/net_tests.o net/loopback.o net/loopback_tests.o net/ip.o net/filter.o net/filter_tests.o net/ip_tests.o \
		net/arp.o net/arp_tests.o net/icmp.o net/icmp_tests.o net/net_proxy.o net/netif_lkpi.o net/ping.o net/udp.o net/udp_tests.o \
		net/socket.o net/inet_socket.o net/socket_tests.o net/tcp.o net/tcp_tests.o net/dhcp.o acpi_aml.o acpi_pm.o acpi_button.o acpi_hotkeys.o acpi_crs.o dmi.o power.o efi_rt.o \
		usb/usb_dma.o usb/usb_core.o usb/usb_urb.o usb/xhci/xhci_ring.o usb/xhci/xhci.o usb/xhci/xhci_cmd.o usb/xhci/xhci_port.o \
		usb/xhci/xhci_control.o usb/usb_hid.o usb/usb_storage.o usb/usb_hub.o usb/hid_parser.o usb/usb_uas.o boot_splash.o kthread.o workqueue.o \
		irq_threaded.o ksymtab.o ksymtab_exports.o flight.o nmi_wd.o hangdump.o kur_loader.o sha256.o bus.o aur_loader.o dma_user.o gfx/dock.o gfx/menubar.o gfx/uiprefs.o gfx/notify.o gfx/osd.o gfx/levels.o gfx/sysstatus.o backlight.o audio_ctl.o gfx/cursor.o gfx/about.o gfx/brand.o gfx/theme.o irq_user.o aur_bus.o block_proxy.o input_proxy.o gpu_proxy.o msi_user.o usb/usb_proxy.o usb/usb_lkpi.o blk_lkpi.o kmod_sys.o vmap.o random.o seccomp.o userns.o

		 
TARGET  = kernel.elf

all: $(TARGET)

# Tabla de simbolos del kernel (ksyms.c): enlace previo con tabla vacia,
# gen_ksyms.sh (nm) -> ksyms_gen.h y enlace final con la tabla. Los arrays son
# de tamano fijo, asi que las direcciones del segundo enlace son las del primero.
$(TARGET): $(OBJS) ksyms.c ksyms.h gen_ksyms.sh linker.ld
	$(CC) $(CFLAGS) -DKSYMS_EMPTY -c ksyms.c -o ksyms_pre.o
	$(LD) $(LDFLAGS) -o kernel.pre.elf $(OBJS) ksyms_pre.o
	./gen_ksyms.sh kernel.pre.elf > ksyms_gen.h
	$(CC) $(CFLAGS) -c ksyms.c -o ksyms.o
	$(LD) $(LDFLAGS) -o $@ $(OBJS) ksyms.o
	@nm -n kernel.pre.elf | grep -v 'ksyms\|__text_end' | awk '$$2 ~ /^[tT]$$/ {print $$1" "$$3}' > .ksyms_a.txt; \
	 nm -n $@ | grep -v 'ksyms\|__text_end' | awk '$$2 ~ /^[tT]$$/ {print $$1" "$$3}' > .ksyms_b.txt; \
	 cmp -s .ksyms_a.txt .ksyms_b.txt || echo "AVISO: la tabla de simbolos no coincide con el kernel final"; rm -f .ksyms_a.txt .ksyms_b.txt

linker.ld: linker.ld.in memlayout.h
	cpp -P -undef -D__LINKER__ -I. -x c $< -o $@

# Dependencias de cabeceras (-MMD genera un .d junto a cada .o): sin esto,
# tocar un .h dejaba objetos viejos con otro layout de struct y el kernel
# arrancaba roto (dock sin pintar, tests fallando...).
DEPFLAGS = -MMD -MP

%.o: %.c
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

# El compositor y las primitivas gráficas son casi todo bucles por píxel: a
# -O0 van varias veces más lentos, y era lo que hacía que la ventana fuera a
# saltos al arrastrarla. Se compilan a -O2 aunque el resto del kernel siga a
# -O0 para depurar (-g y el frame pointer se mantienen).
GFX_CFLAGS = $(CFLAGS) -O2 -fno-strict-aliasing -fno-tree-loop-distribute-patterns
GFX_DEPS = gfx/gfx.h gfx/theme.h gfx/window.h gfx/compositor.h gfx/dock.h \
           gfx/menubar.h gfx/taskbar.h gfx/cursor.h gfx/winsrv.h gfx/about.h gfx/brand.h gfx/brand_emblem_data.h gfx/brand_wordmark_data.h \
           simd.h

gfx/%.o: gfx/%.c $(GFX_DEPS)
	$(CC) $(GFX_CFLAGS) $(DEPFLAGS) -c $< -o $@

simd.o: simd.c simd.h
	$(CC) $(GFX_CFLAGS) $(DEPFLAGS) -c $< -o $@

# Camino caliente de red (checksum, IP, TCP, pool de skbs y copias): a -O0 la
# suma de checksum y las copias por trama costaban mas que la propia NIC y
# limitaban las descargas. -fno-tree-loop-distribute-patterns evita que GCC
# convierta los bucles de string.c en llamadas a si mismos.
NET_HOT_OBJS = net/checksum.o net/tcp.o net/ip.o net/skb.o net/netif.o \
               net/netif_lkpi.o net/udp.o string.o
NET_HOT_CFLAGS = $(CFLAGS) -O2 -fno-strict-aliasing \
                 -fno-tree-loop-distribute-patterns

$(NET_HOT_OBJS): %.o: %.c
	$(CC) $(NET_HOT_CFLAGS) $(DEPFLAGS) -c $< -o $@

# Hardware (disco, USB, red, PCI/ACPI, interrupciones, temporizadores, SMP):
# sigue a -O0 como siempre. Son bucles de espera sobre registros y DMA donde
# un acceso sin volatile o un retardo hecho con un bucle cambiaria con el
# optimizador; no ganan nada medible y el riesgo es colgar el arranque en un
# equipo real. El resto del kernel (memoria, fallos de pagina, VFS, ext2,
# planificador, syscalls) va a -O2. La red caliente (NET_HOT_OBJS) ya iba a -O2.
HW_O0_OBJS = serial.o ps2.o rtc.o pci.o acpi.o apic.o time.o ipi.o smp_boot.o \
             ata_pio.o ata_common.o atapi.o ata_dma.o ahci.o nvme.o block.o part.o bootdev.o \
             fsprobe.o iso9660.o acpi_aml.o acpi_pm.o acpi_button.o acpi_hotkeys.o acpi_crs.o dmi.o backlight.o audio_ctl.o power.o efi_rt.o \
             iommu.o irq_threaded.o irq_user.o msi_user.o dma_user.o block_proxy.o \
             input_proxy.o gpu_proxy.o aur_bus.o bus.o evdev.o input.o \
             net/loopback.o net/arp.o net/icmp.o net/net_proxy.o net/ping.o \
             net/socket.o net/inet_socket.o net/dhcp.o \
             usb/usb_dma.o usb/usb_core.o usb/usb_urb.o usb/xhci/xhci_ring.o \
             usb/xhci/xhci.o usb/xhci/xhci_cmd.o usb/xhci/xhci_port.o \
             usb/xhci/xhci_control.o usb/usb_hid.o usb/usb_storage.o usb/usb_hub.o \
             usb/hid_parser.o usb/usb_uas.o usb/usb_proxy.o usb/usb_lkpi.o
HW_O0_CFLAGS = $(CFLAGS) -O0

$(HW_O0_OBJS): %.o: %.c
	$(CC) $(HW_O0_CFLAGS) $(DEPFLAGS) -c $< -o $@

%.o: %.asm
	$(AS) -f elf64 $< -o $@

# ---------------------------------------------------------------------------
# Trampoline SMP: se ensambla a binario plano y se convierte a .o con
# objcopy. Los símbolos se renombran a smp_trampoline_{start,end,size}.
# ---------------------------------------------------------------------------
smp_trampoline.bin: smp_trampoline.asm
	$(AS) -f bin $< -o $@

smp_trampoline.o: smp_trampoline.bin
	objcopy -I binary -O elf64-x86-64 -B i386:x86-64 \
	        --rename-section .data=.smp_trampoline,alloc,load,readonly,data,contents \
	        --redefine-sym _binary_smp_trampoline_bin_start=smp_trampoline_start \
	        --redefine-sym _binary_smp_trampoline_bin_end=smp_trampoline_end \
	        --redefine-sym _binary_smp_trampoline_bin_size=smp_trampoline_size \
	        --add-section .note.GNU-stack=/dev/null \
	        $< $@

# ---------------------------------------------------------------------------
# vDSO: shared object embebido como blob.
#
# Se construye con el toolchain del host (gcc + ld + objcopy) y se
# embebe como blob (mismo truco que smp_trampoline.o). En runtime el
# kernel copia el blob a una pagina y la mapea en cada exec.
#
# El vDSO no tiene GOT/PLT/relocations: solo immediatos. Por eso puede
# vivir a VMA fija sin que el kernel tenga que aplicar parches.
# ---------------------------------------------------------------------------
VDSO_OBJ      = vdso/vdso.o
VDSO_SO       = vdso/vdso.so
VDSO_BLOB_OBJ = vdso_blob.o

$(VDSO_OBJ): vdso/vdso_user.c vdso/vdso_defs.h
	$(CC) -c -O2 -Wall -Wextra -fPIC -fvisibility=hidden -fno-stack-protector \
	      -fcf-protection=none -fno-tree-vectorize \
	      -ffreestanding -nostdlib -fno-asynchronous-unwind-tables \
	      $< -o $@

$(VDSO_SO): $(VDSO_OBJ) vdso/vdso.ld vdso/vdso.map
	ld -shared -T vdso/vdso.ld \
	   --version-script=vdso/vdso.map \
	   --hash-style=sysv \
	   --build-id=none -nostdlib \
	   -o $@ $(VDSO_OBJ)

# objcopy del .so ENTERO (no -O binary: queremos conservar el ELF
# header, program headers y secciones dinamicas).
$(VDSO_BLOB_OBJ): $(VDSO_SO)
	objcopy -I binary -O elf64-x86-64 -B i386:x86-64 \
	        --rename-section .data=.vdso_blob,alloc,load,readonly,data,contents \
	        --redefine-sym _binary_vdso_vdso_so_start=vdso_blob_start \
	        --redefine-sym _binary_vdso_vdso_so_end=vdso_blob_end \
	        --redefine-sym _binary_vdso_vdso_so_size=vdso_blob_size \
	        --add-section .note.GNU-stack=/dev/null \
	        $(VDSO_SO) $@


-include $(OBJS:.o=.d)

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(TARGET) smp_trampoline.bin linker.ld \
	      $(VDSO_OBJ) $(VDSO_SO) $(VDSO_BLOB_OBJ) ksyms.o ksyms_pre.o ksyms_gen.h kernel.pre.elf

.PHONY: all clean