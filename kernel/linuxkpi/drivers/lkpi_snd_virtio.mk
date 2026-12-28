# lkpi_snd_virtio.kur: virtio-snd de Linux (QEMU "-device virtio-sound-pci"). Sobre lkpi_snd.kur + lkpi_virtio.kur.
include kernel/linuxkpi/drivers/lkpi_snd_cflags.mk
LKPI_DRV_SRCDIR := $(LKPI_LINUX)/sound/virtio
LKPI_DRV_SRCS   := virtio_card.c virtio_chmap.c virtio_ctl_msg.c virtio_jack.c virtio_kctl.c \
                   virtio_pcm.c virtio_pcm_msg.c virtio_pcm_ops.c
LKPI_DRV_LOCAL_SRCS :=
LKPI_DRV_CFLAGS := $(LKPI_SND_CFLAGS) -DCONFIG_SND_VIRTIO=1
LKPI_DRV_INSTALL := linuxkpi
