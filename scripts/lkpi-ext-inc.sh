#!/bin/sh
# Vista de las cabeceras de interfaz del arbol de Linux que la capa usa tal
# cual (UAPI de virtio, include/drm y uapi/drm), sin copiarlas al repo:
# build/linuxkpi/ext-inc/ con enlaces simbolicos al arbol descargado
# (scripts/fetch-linux-drivers.sh). Va al final de la ruta de includes, asi que
# las cabeceras propias de include/linuxkpi mandan siempre.
#   linux/<f>          UAPI sin cabecera propia del mismo nombre (virtio_ids.h ...)
#   uapi/linux/<f>     toda la UAPI de virtio (virtio_ring.h, virtio_config.h ...)
#   drm/<f>            include/drm/* y uapi/drm/* (drm_fourcc.h, drm_mode.h ...)
#   linux/hdmi.h, media-bus-format.h, cec*.h, video/*  (declaraciones de HDMI y video)
set -e
cd "$(dirname "$0")/.."
SRC=${LKPI_LINUX:-build/linuxkpi_src/linux}
OUT=build/linuxkpi/ext-inc
[ -d "$SRC/include/uapi" ] || exit 0
STAMP="$OUT/.stamp"
WANT="$(cat "$SRC/.aurora-version" 2>/dev/null || echo none)+net26+snd6"
[ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$WANT" ] && exit 0
rm -rf "$OUT"
mkdir -p "$OUT/linux" "$OUT/uapi/linux" "$OUT/drm"
ABS=$(cd "$SRC" && pwd)
for f in "$ABS"/include/uapi/linux/virtio_*.h; do
	b=$(basename "$f")
	ln -sf "$f" "$OUT/uapi/linux/$b"
	[ -e "include/linuxkpi/linux/$b" ] || ln -sf "$f" "$OUT/linux/$b"
done
if [ -d "$ABS/include/drm" ]; then
	mkdir -p "$OUT/uapi/drm"
	# kernel primero (como en Linux, include/ antes que include/uapi/), UAPI despues
	for f in "$ABS"/include/drm/*.h; do
		[ -e "$f" ] && ln -sf "$f" "$OUT/drm/$(basename "$f")"
	done
	for d in "$ABS"/include/drm/*/; do
		[ -d "$d" ] && ln -sfn "${d%/}" "$OUT/drm/$(basename "$d")"
	done
	for f in "$ABS"/include/uapi/drm/*.h; do
		b=$(basename "$f")
		ln -sf "$f" "$OUT/uapi/drm/$b"
		[ -e "$OUT/drm/$b" ] || ln -sf "$f" "$OUT/drm/$b"
	done
fi
# Cabeceras de subsistemas que DRM usa tal cual (solo declaraciones): HDMI,
# videomode/display_timing/cmdline y los formatos de bus de media.
for h in hdmi.h aperture.h screen_info.h; do
	[ -e "$ABS/include/linux/$h" ] && [ ! -e "include/linuxkpi/linux/$h" ] && ln -sf "$ABS/include/linux/$h" "$OUT/linux/$h"
done
for h in media-bus-format.h cec.h cec-funcs.h fb.h vesa.h screen_info.h; do
	[ -e "$ABS/include/uapi/linux/$h" ] || continue
	ln -sf "$ABS/include/uapi/linux/$h" "$OUT/uapi/linux/$h"
	[ -e "include/linuxkpi/linux/$h" ] || ln -sf "$ABS/include/uapi/linux/$h" "$OUT/linux/$h"
done
# Red (Plan_Red.md): cabeceras de Ethernet/MII/ethtool/phylib/IP del arbol tal
# cual (declaraciones). Las propias de include/linuxkpi/linux mandan siempre;
# estas solo rellenan lo que no tiene version propia (kernel primero, UAPI despues).
mkdir -p "$OUT/net" "$OUT/kreal"
ln -sf "$ABS/include/linux/ethtool.h" "$OUT/kreal/ethtool.h"
ln -sf "$ABS/include/net/genetlink.h" "$OUT/kreal/genetlink.h"
for f in "$ABS"/include/uapi/linux/*.h; do [ -e "$OUT/uapi/linux/$(basename "$f")" ] || ln -sf "$f" "$OUT/uapi/linux/$(basename "$f")"; done
ln -sfn "$ABS/include/uapi/linux/hdlc" "$OUT/linux/hdlc"
for h in if.h libc-compat.h; do [ -e "include/linuxkpi/linux/$h" ] || [ -e "$OUT/linux/$h" ] || ln -sf "$ABS/include/uapi/linux/$h" "$OUT/linux/$h"; done
for h in if_ether.h netlink.h; do ln -sf "$ABS/include/uapi/linux/$h" "$OUT/uapi/linux/$h"; done
for h in ethtool.h mii.h mdio.h phy.h linkmode.h mii_timestamper.h \
         if_link.h ethtool_netlink.h net_tstamp.h \
         phylib_stubs.h in6.h icmp.h brcmphy.h; do
	if [ -e "$ABS/include/uapi/linux/$h" ]; then
		ln -sf "$ABS/include/uapi/linux/$h" "$OUT/uapi/linux/$h"
	fi
	if [ -e "include/linuxkpi/linux/$h" ]; then continue; fi
	if [ -e "$ABS/include/linux/$h" ]; then ln -sf "$ABS/include/linux/$h" "$OUT/linux/$h"
	elif [ -e "$ABS/include/uapi/linux/$h" ]; then ln -sf "$ABS/include/uapi/linux/$h" "$OUT/linux/$h"; fi
done
for h in eee.h; do
	[ -e "$ABS/include/net/$h" ] && ln -sf "$ABS/include/net/$h" "$OUT/net/$h"
done
mkdir -p "$OUT/linux/platform_data"
[ -e "$ABS/include/linux/platform_data/simplefb.h" ] && ln -sf "$ABS/include/linux/platform_data/simplefb.h" "$OUT/linux/platform_data/simplefb.h"
[ -d "$ABS/include/video" ] && ln -sfn "$ABS/include/video" "$OUT/video"
# Wi-Fi (Plan_Red.md N7): cabeceras de cfg80211/mac80211/ieee80211 del arbol tal cual.
for h in ieee80211.h if_arp.h wireless.h nl80211.h rfkill.h mpls.h genetlink.h once_lite.h; do
	if [ -e "$ABS/include/uapi/linux/$h" ]; then ln -sf "$ABS/include/uapi/linux/$h" "$OUT/uapi/linux/$h"; fi
	[ -e "include/linuxkpi/linux/$h" ] && continue
	if [ -e "$ABS/include/linux/$h" ]; then ln -sf "$ABS/include/linux/$h" "$OUT/linux/$h"
	elif [ -e "$ABS/include/uapi/linux/$h" ]; then ln -sf "$ABS/include/uapi/linux/$h" "$OUT/linux/$h"; fi
done
for f in "$ABS"/include/linux/ieee80211-*.h; do [ -e "$f" ] && ln -sf "$f" "$OUT/linux/$(basename "$f")"; done
ln -sf "$ABS/include/net/mac80211.h" "$OUT/kreal/mac80211.h"
for h in dropreason.h dropreason-core.h codel.h codel_impl.h fq.h fq_impl.h netlink.h cfg80211.h regulatory.h ieee80211_radiotap.h cfg80211-wext.h iw_handler.h; do
	[ -e "include/linuxkpi/net/$h" ] || { [ -e "$ABS/include/net/$h" ] && ln -sf "$ABS/include/net/$h" "$OUT/net/$h"; }
done
# USB (Plan_Red.md N8): usb.h, usb/*.h y la UAPI de ch9/cdc del arbol tal cual.
ln -sfn "$ABS/include/uapi/linux/usb" "$OUT/uapi/linux/usb"
[ -e "include/linuxkpi/linux/usb.h" ] || ln -sf "$ABS/include/linux/usb.h" "$OUT/linux/usb.h"
[ -e "include/linuxkpi/linux/usb" ] || ln -sfn "$ABS/include/linux/usb" "$OUT/linux/usb"
for h in rndis.h crc16.h; do
	[ -e "include/linuxkpi/linux/$h" ] || { [ -e "$ABS/include/linux/$h" ] && ln -sf "$ABS/include/linux/$h" "$OUT/linux/$h"; }
done

# mt76 (Plan_Red.md): cabecera de Airoha NPU del arbol (sin NPU: stubs en linea).
mkdir -p "$OUT/linux/soc/airoha"
ln -sf "$ABS/include/linux/soc/airoha/airoha_offload.h" "$OUT/linux/soc/airoha/airoha_offload.h"

# phylink (asix, smsc95xx): cabecera del arbol; la implementacion minima es net/phylink.c
for h in phylink.h; do
	[ -e "include/linuxkpi/linux/$h" ] || ln -sf "$ABS/include/linux/$h" "$OUT/linux/$h"
done
mkdir -p "$OUT/net"
[ -e "include/linuxkpi/net/eee.h" ] || ln -sf "$ABS/include/net/eee.h" "$OUT/net/eee.h"
# Bluetooth: cabeceras del arbol tal cual (hci_core.h, hci.h, bluetooth.h ...)
ln -sfn "$ABS/include/net/bluetooth" "$OUT/net/bluetooth"
# MEI y lector de tarjetas Realtek (rtsx) + MMC/SD: cabeceras del arbol tal cual.
for h in mei.h mei_uuid.h; do
	ln -sf "$ABS/include/uapi/linux/$h" "$OUT/uapi/linux/$h"
	[ -e "include/linuxkpi/linux/$h" ] || ln -sf "$ABS/include/uapi/linux/$h" "$OUT/linux/$h"
done
for h in mei_cl_bus.h mei_aux.h; do
	[ -e "include/linuxkpi/linux/$h" ] || ln -sf "$ABS/include/linux/$h" "$OUT/linux/$h"
done
[ -d "$ABS/include/linux/mmc" ] && [ ! -e "include/linuxkpi/linux/mmc" ] && ln -sfn "$ABS/include/linux/mmc" "$OUT/linux/mmc"
mkdir -p "$OUT/linux/mfd"
for h in core.h; do [ -e "include/linuxkpi/linux/mfd/$h" ] || ln -sf "$ABS/include/linux/mfd/$h" "$OUT/linux/mfd/$h"; done
for h in rtsx_pci.h rtsx_common.h rtsx_usb.h; do
	[ -e "include/linuxkpi/linux/$h" ] || ln -sf "$ABS/include/linux/$h" "$OUT/linux/$h"
done
echo "$WANT" > "$STAMP"

# Framework de componentes (HDA <-> i915): la cabecera real; la implementacion es kernel/linuxkpi/base/component.c.
ln -sf "$ABS/include/linux/component.h" "$OUT/linux/component.h"
# Sonido (ALSA): include/sound y la UAPI de sound/ del arbol tal cual.
mkdir -p "$OUT/sound"
for f in "$ABS"/include/sound/*; do ln -sfn "$f" "$OUT/sound/$(basename "$f")"; done
for f in "$ABS"/include/uapi/sound/*; do [ -e "$OUT/sound/$(basename "$f")" ] || ln -sfn "$f" "$OUT/sound/$(basename "$f")"; done
ln -sfn "$ABS/include/uapi/sound" "$OUT/uapi/sound"

# Todos los PCI_VENDOR_ID_*/PCI_DEVICE_ID_* del pci_ids.h real que el de la capa no trae (HDA de Intel, etc.).
awk '/^#define[ \t]+PCI_(VENDOR|DEVICE)_ID_[A-Za-z0-9_]+[ \t]+0x[0-9a-fA-F]+/ { print "#ifndef " $2 "\n#define " $2 " " $3 "\n#endif" }' \
	"$ABS/include/linux/pci_ids.h" > "$OUT/linux/pci_ids_real.h"
