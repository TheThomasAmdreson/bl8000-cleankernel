#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Native rebuild on a separate ARM64 Alpine workstation. Never run on the
# test phone. No installation into the host, no download or device access.
set -eu
umask 077
[ "$#" = 4 ] || {
    echo 'Usage: build-runtime.sh mesa-24.3.4.tar.xz bl8000-weston-aarch64.tar.gz gl-renderer.so NEW_DIR' >&2
    exit 2
}
[ "$(uname -m)" = aarch64 ] && [ -f /lib/ld-musl-aarch64.so.1 ] || {
    echo 'Use an ARM64 musl build environment.' >&2
    exit 2
}
case "$(uname -r)" in *bl8000*) echo 'Not on the test phone.' >&2; exit 2 ;; esac
src=$(realpath "$1")
west=$(realpath "$2")
renderer=$(realpath "$3")
here=$(CDPATH='' cd -- "$(dirname "$0")" && pwd -P)
for tool in meson ninja python3 cc c++ pkg-config strip; do command -v "$tool" >/dev/null; done
pkg-config --exists libdrm wayland-client cairo
mkdir -m 700 -- "$4"
cd "$4"
mkdir -p runtime/bin runtime/modules runtime/lib/gbm
python3 -I -B "$here/prepare_mesa.py" "$src" mesa
meson setup build mesa --prefix=/run/bl8000-gl --libdir=lib --wrap-mode=nofallback \
    -Dbuildtype=release -Doptimization=2 -Dplatforms= -Degl-native-platform=drm \
    -Degl=enabled -Dgbm=enabled -Dgles2=enabled -Dgles1=disabled -Dopengl=true \
    -Dglx=disabled -Dgallium-drivers=panfrost -Dvulkan-drivers= -Dllvm=disabled \
    -Dlibunwind=disabled -Dgallium-va=disabled -Dgallium-vdpau=disabled \
    -Dlmsensors=disabled -Dvalgrind=disabled -Dzstd=disabled -Dglvnd=disabled \
    -Dbuild-tests=false -Dxmlconfig=disabled -Dshader-cache=disabled \
    -Dvideo-codecs= -Ddefault_library=shared
ninja -C build -j "${JOBS:-3}"
DESTDIR="$PWD/stage" meson install -C build --no-rebuild
prefix=$PWD/stage/run/bl8000-gl
set -- -std=gnu11 -O2 -Wall -Wextra -Wformat=2 -Werror -fPIE -pie -fstack-protector-strong -s
# shellcheck disable=SC2046
cc "$@" -I"$prefix/include" $(pkg-config --cflags libdrm) "$here/egl-probe.c" \
   -L"$prefix/lib" -Wl,-rpath-link,"$prefix/lib" -lEGL -lGLESv2 -lgbm \
   $(pkg-config --libs libdrm) -o runtime/bin/bl8000-egl
# shellcheck disable=SC2046
cc "$@" "$here/frames.c" $(pkg-config --libs wayland-client cairo) -o runtime/bin/bl8000-frames
for n in libEGL.so.1 libGLESv2.so.2 libgbm.so.1 libglapi.so.0 libgallium-24.3.4.so gbm/dri_gbm.so; do
    cp -L "$prefix/lib/$n" "runtime/lib/$n"
    strip --strip-debug "runtime/lib/$n"
done
cp "$renderer" runtime/modules/gl-renderer.so
python3 -I -B "$here/bundle.py" runtime "$west" bl8000-gl-aarch64.tar.gz
