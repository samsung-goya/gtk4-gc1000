FROM docker.io/library/alpine:3.25
RUN apk add --no-progress clang lld llvm compiler-rt meson ninja pkgconf glib-dev gobject-introspection-dev sassc wayland-dev wayland-protocols python3 perl gettext-dev shaderc gdk-pixbuf-dev libxml2-utils file bash
RUN mkdir -p /sys-arm/etc/apk/keys && cp /usr/share/apk/keys/armv7/* /sys-arm/etc/apk/keys/ && cp /etc/apk/repositories /sys-arm/etc/apk/ && \
  apk --root /sys-arm --arch armv7 --initdb --no-scripts --no-progress add musl-dev gcc g++ gtk4.0-dev at-spi2-core-dev gdk-pixbuf-dev glib-dev libepoxy-dev libxext-dev libxi-dev libxinerama-dev libxkbcommon-dev vulkan-headers vulkan-loader-dev wayland-dev wayland-protocols cairo-dev cups-dev expat-dev fontconfig-dev graphene-dev gst-plugins-bad-dev gstreamer-dev libx11-dev libxcomposite-dev libxcursor-dev libxdamage-dev libxfixes-dev libxrandr-dev pango-dev librsvg-dev tiff-dev zlib-dev gnutls-dev iso-codes-dev
# clang 23 miscompiles GTK's CSS parser at -O2, so use the same gcc as Alpine
COPY nura.rsa.pub /etc/apk/keys/build.postmarketos.org.rsa.pub
RUN echo http://mirror.nura.eco/postmarketos/v26.12 >> /etc/apk/repositories && apk add --no-progress gcc-armv7 g++-armv7 binutils-armv7
