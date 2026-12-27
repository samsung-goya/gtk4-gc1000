#!/usr/bin/env bash
# Try a build on the tablet, in /var/tmp/es2, next to the installed GTK. TABLET=address picks another address.
#   tablet.sh push           copy the build, the test programs and tools/u (build with DEMOS=true for GTK's demos)
#   tablet.sh turn           compare turned and mirrored pictures with CPU drawing
#   tablet.sh bench          scrolling speed, this renderer against the CPU
#   tablet.sh shot PROGRAM   take a picture with both, as build/shot.png
#   tablet.sh log PROGRAM    list what the CPU still draws
# The screen must be unlocked, as Phosh slows apps down behind the lock screen.
set -euo pipefail; cd "$(dirname "$0")/.."
T="ssh -o BatchMode=yes -o ConnectTimeout=4 root@${TABLET:-172.16.42.1}"; D=/var/tmp/es2
ES2="LD_LIBRARY_PATH=$D MESA_LOADER_DRIVER_OVERRIDE=etnaviv GSK_RENDERER=es2"
case ${1:-} in
push)	mkdir -p build/push
	cp tools/scroll.c tools/turn.c build/push/
	./build.sh run 'cd push; for p in scroll turn; do armv7-alpine-linux-musleabihf-gcc --sysroot=/sys-arm -march=armv7-a -mfpu=neon -mfloat-abi=hard -O1 $p.c -o $p $(PKG_CONFIG_LIBDIR=/sys-arm/usr/lib/pkgconfig:/sys-arm/usr/share/pkgconfig PKG_CONFIG_SYSROOT_DIR=/sys-arm pkgconf --cflags --libs gtk4) -Wl,--allow-shlib-undefined; rm $p.c; done
		for f in ../out/gtk/libgtk-4.so.1.*[0-9] ../out/demos/widget-factory/gtk4-widget-factory ../out/demos/gtk-demo/gtk4-demo; do [ ! -f $f ] || armv7-alpine-linux-musleabihf-strip -o $(basename $f) $f; done; mv libgtk-4.so.1.*[0-9] libgtk-4.so.1'
	tar cf - -C build/push . | $T "mkdir -p $D; tar xf - -C $D; chmod -R a+rX $D"
	$T 'cat > /root/u; chmod 755 /root/u' < tools/u;;
turn)	$T "/root/u '$ES2 $D/turn'";;
bench)	for m in "" rich; do for v in "$ES2" "GSK_RENDERER=cairo"; do echo "${m:-plain} ${v##*=}: $($T "/root/u 'export $v; timeout 22 $D/scroll $m'" 2>&1 | grep -E 'RESULT|rror|WARN' | sed 's/.*Renderer //' | head -3)"; done; done;;
shot)	for v in es2 cairo; do $T "s=\$(loginctl --no-legend | awk '\$3==\"user\"{print \$1;exit}'); [ \"\$(loginctl show-session \$s -p LockedHint --value)\" = no ] || { echo LOCKED >&2; exit 1; }; /root/u 'export $ES2 GSK_RENDERER=$v; timeout 11 $2' >/dev/null 2>&1 & sleep 8.5; /root/u 'grim /tmp/shot.png'; cat /tmp/shot.png; rm /tmp/shot.png; wait" > "build/shot-$v.png" || true; done
	python3 -c "
from PIL import Image
a,b=[Image.open('build/shot-%s.png'%v).convert('RGB') for v in ('es2','cairo')]; o=Image.new('RGB',(a.width+b.width+8,max(a.height,b.height)),'red'); o.paste(a,(0,0)); o.paste(b,(a.width+8,0)); o.save('build/shot.png')";;
log)	$T "/root/u 'export $ES2 GSK_DEBUG=renderer,fallback; timeout 8 $2'" 2>&1 | grep -vE "portal|^ *$" | sed -E 's/, [0-9]+ x [0-9]+//' | sort | uniq -c | sort -rn | head -25 | cut -c1-200;;
*)	sed -n '2,8s/^# \?//p' "$0";;
esac
