# The compositor pairs the mmp display with the etnaviv GPU. Apps get their
# memory from the GPU instead, as the area for the display is small.
if [ -n "$WAYLAND_DISPLAY" ]; then
	export MESA_LOADER_DRIVER_OVERRIDE=etnaviv
else
	export MESA_LOADER_DRIVER_OVERRIDE=armada-drm
fi
export MOZ_ENABLE_WAYLAND=1

# GTK 4 with a renderer for OpenGL ES 2. It only fits the version
# it was made for, so go back to the CPU after an update of GTK.
if [ -e /usr/lib/gtk4-gc1000/libgtk-4.so.1 ] && [ -e /usr/lib/libgtk-4.so.1.2400.2 ]; then
	export LD_LIBRARY_PATH=/usr/lib/gtk4-gc1000
	export GSK_RENDERER=es2
else
	export GSK_RENDERER=cairo
fi
