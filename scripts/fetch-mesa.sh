#!/bin/bash
# scripts/fetch-mesa.sh — Mesa de Ubuntu (sin compilar ni tocar) para clientes
# OpenGL/EGL por software (llvmpipe/softpipe) dentro de AuroraOS:
#   libgallium (DRI swrast/kms_swrast), libLLVM, libEGL/libGLESv2/libgbm y las
#   librerias que arrastran. Las libs van a libs/glibc/, los drivers DRI a
#   precompiled/usr/lib/x86_64-linux-gnu/dri.
# Los clientes Wayland usan la plataforma EGL "wayland" con wl_shm (swrast): no
# hace falta DRM ni dma-buf.
#
# Uso:  scripts/fetch-mesa.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STAGE="$ROOT/build/mesa_stage"
DEBS="$STAGE/debs"
X="$STAGE/root"
LIBDIR="$ROOT/libs/glibc/lib/x86_64-linux-gnu"
PRE="$ROOT/precompiled"
MULTI=usr/lib/x86_64-linux-gnu

PKGS=(
    mesa-libgallium libgl1-mesa-dri libegl-mesa0 libgbm1 libglapi-mesa
    libegl1 libgles2 libglvnd0 libgl1 libglx-mesa0 libglx0 libopengl0
    libllvm20 libdrm-amdgpu1 libdrm-intel1 libdrm-radeon1 libdrm-nouveau2
    libpciaccess0 libsensors5 libelf1t64 libx11-xcb1 libxcb-dri3-0
    libxcb-present0 libxcb-randr0 libxcb-sync1 libxcb-xfixes0 libxcb-shm0
    libxcb-dri2-0 libxcb-glx0 libxshmfence1 libexpat1 libzstd1 libstdc++6
    libxxf86vm1 libxext6 libxfixes3 libx11-6 libxcb1 libxau6 libxdmcp6
    libedit2 libbsd0 libmd0 libtinfo6 libxml2 libicu74 liblzma5
    # Video por hardware (VA-API): i965 para Intel Gen4-Gen9 (Haswell...), vainfo para comprobarlo
    i965-va-driver libva2 libva-drm2 libva-wayland2 libva-x11-2 vainfo
    # FFmpeg del sistema para Firefox (H.264/AAC de YouTube y VA-API por H.264 en
    # Haswell); sin el, Firefox tiraba de OpenH264 (gmpopenh264), que se cae.
    libavcodec60 libavutil58 libswresample4 libaom3 libcodec2-1.2 libdav1d7 libgsm1
    libhwy1t64 libjxl0.7 liblcms2-2 libmp3lame0 libnuma1 libogg0 libopenjp2-7 libopus0
    librav1e0 libshine3 libsnappy1v5 libsoxr0 libspeex1 libsvtav1enc1d1 libtheora0
    libtwolame0 libvorbis0a libvorbisenc2 libvpl2 libvpx9 libwebp7 libwebpmux3
    libx264-164 libx265-199 libxvidcore4 libzvbi0t64 libzvbi-common libgomp1
    libsharpyuv0 libdeflate0 libjbig0 libjpeg-turbo8 libjpeg8 liblerc4 libtiff6
    libcairo-gobject2 libgdk-pixbuf-2.0-0 librsvg2-2 ocl-icd-libopencl1 libvdpau1 libbrotli1
    "$@"
)
mkdir -p "$DEBS" "$X" "$LIBDIR" "$PRE/$MULTI"
cd "$DEBS"
# Independiente del host (en Kali apt daria otra glibc): indice de Ubuntu 24.04.
NODEPS=1 python3 "$ROOT/scripts/ubuntu-fetch-debs.py" "$DEBS" '^$' "${PKGS[@]}"
for d in *.deb; do dpkg-deb -x "$d" "$X"; done

# Librerias -> libs/glibc (no se pisan las que ya estan: son de la misma distro).
find "$X/$MULTI" -maxdepth 1 \( -type f -o -type l \) -name '*.so*' |
while read -r f; do
    b="$(basename "$f")"
    [ -e "$LIBDIR/$b" ] || [ -L "$LIBDIR/$b" ] || cp -a "$f" "$LIBDIR/$b"
done
# Las de Mesa SI se pisan: libEGL_mesa, libGLX_mesa, libgbm y los DRI enlazan
# contra libgallium-<version exacta>.so, con simbolos versionados por ese
# nombre. Si Ubuntu sube Mesa (p. ej. 0ubuntu0.24.04.4 -> .5) y se mezclan,
# EGL/GLX de Mesa no cargan ("libgallium-...4.so: cannot open shared object").
for f in "$X/$MULTI"/libEGL_mesa.so* "$X/$MULTI"/libGLX_mesa.so* "$X/$MULTI"/libgbm.so* \
         "$X/$MULTI"/libglapi.so* "$X/$MULTI"/libgallium-*.so; do
    [ -e "$f" ] || [ -L "$f" ] || continue
    rm -f "$LIBDIR/$(basename "$f")"
    cp -a "$f" "$LIBDIR/"
done
# libgallium de versiones anteriores: fuera.
for f in "$LIBDIR"/libgallium-*.so; do
    [ -e "$X/$MULTI/$(basename "$f")" ] || rm -f "$f"
done
# Los .so DRI.
mkdir -p "$PRE/$MULTI/dri"
[ -d "$X/$MULTI/dri" ] && cp -a "$X/$MULTI/dri/." "$PRE/$MULTI/dri/" || true
# vainfo (comprobar VA-API en el equipo).
[ -x "$X/usr/bin/vainfo" ] && mkdir -p "$PRE/usr/bin" && cp -a "$X/usr/bin/vainfo" "$PRE/usr/bin/" || true
# EGL/vendor de glvnd y plugins de GBM.
for d in usr/share/glvnd usr/share/drirc.d "$MULTI/gbm"; do
    [ -d "$X/$d" ] && mkdir -p "$PRE/$d" && cp -a "$X/$d/." "$PRE/$d/" || true
done
echo "OK: Mesa en libs/glibc y precompiled/$MULTI/dri"
ls -la "$LIBDIR"/libgallium* "$LIBDIR"/libLLVM* 2>/dev/null || true
