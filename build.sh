#!/usr/bin/env bash
# build.sh            build build/gtk4-gc1000.apk
# build.sh renderer   compile only the renderer, to find mistakes quickly
# build.sh run CMD    run a command in the build container, in build/
# DEMOS=true also builds GTK's demos, RELEASE=n sets the release number of the package
set -euo pipefail; cd "$(dirname "$0")"
VERSION=4.24.2
SHA256=05561abc25d1b1400136bf79ab68830cb4b053d1922ae97e551b3f19755bf3cb
URL=https://download.gnome.org/sources/gtk/${VERSION%.*}/gtk-$VERSION.tar.xz

run() { podman run --rm --security-opt label=disable -v "$PWD:/w" -w /w/build gtk4-goya sh -ec "$*"; }

mkdir -p build
if [ "${1:-}" = run ]; then shift; run "$*"; exit; fi

podman image exists gtk4-goya || podman build -t gtk4-goya -f Containerfile .
if [ ! -d build/gtk ]; then
	[ -f build/gtk.tar.xz ] || curl -fsSL --retry 3 -o build/gtk.tar.xz "$URL"
	echo "$SHA256  build/gtk.tar.xz" | sha256sum -c -
	rm -rf build/tmp; mkdir build/tmp
	tar xJf build/gtk.tar.xz -C build/tmp --strip-components=1
	mv build/tmp build/gtk
fi
python3 patch.py build/gtk
[ -f build/out/build.ninja ] || run "meson setup out gtk --cross-file /w/cross.ini --buildtype=release --prefix=/usr --libdir=lib \
	-Dbroadway-backend=true -Dprint-cups=enabled -Dintrospection=disabled -Dbuild-tests=false -Dbuild-testsuite=false \
	-Dbuild-examples=false -Dbuild-demos=${DEMOS:-false} -Dman-pages=false -Ddocumentation=false"

if [ "${1:-}" = renderer ]; then run "ninja -C out gsk/libgsk.a.p/gskes2renderer.c.o"; exit; fi

run "ninja -C out
rm -rf pkg; mkdir -p pkg/usr/lib/gtk4-gc1000 pkg/etc/profile.d
armv7-alpine-linux-musleabihf-strip -o pkg/usr/lib/gtk4-gc1000/libgtk-4.so.1 out/gtk/libgtk-4.so.1.*[0-9]
install -m644 ../package/gtk4-gc1000.sh pkg/etc/profile.d/gtk4-gc1000.sh
chmod 755 pkg/usr/lib/gtk4-gc1000/libgtk-4.so.1
apk mkpkg --xattrs=no --files pkg --output gtk4-gc1000.apk --info name:gtk4-gc1000 --info version:$VERSION-r${RELEASE:-0} --info arch:armv7 \
	--info 'description:GTK 4 drawn by the Vivante GC1000 GPU (OpenGL ES 2)' --info license:LGPL-2.1-or-later \
	--info url:https://github.com/samsung-goya/gtk4-gc1000 --info 'depends:gtk4.0 mesa-gles mesa-dri-gallium'
apk adbdump gtk4-gc1000.apk | sed -n '1,/^paths/p'"
ls -l build/gtk4-gc1000.apk
