# gtk4-gc1000

GTK 4 that draws with the GPU of the Samsung Galaxy Tab 3 Lite 7.0 (SM-T110, goyawifi).

GTK 4's own GPU renderer needs OpenGL ES 3. The Vivante GC1000 in this tablet only has OpenGL ES 2, so GTK 4 apps are normally drawn by the CPU. This is GTK 4.24.2 with one more renderer, written for OpenGL ES 2. It gives up some exactness for speed.

| | CPU drawing | gtk4-gc1000 |
|---|---|---|
| Scrolling a full-screen list | 14 to 17 fps, 85 % CPU | 50 to 60 fps, 24 % CPU |
| The same with rounded, bordered rows | 9 to 12 fps, 85 % CPU | 40 to 60 fps, 28 % CPU |
| 720p H.264 video at 30 fps, in Light Video (livi) | 163 % CPU | 31 % CPU |
| 1080p H.264 video at 30 fps | not measured | 28 fps, 40 % CPU |

100 % is one of the two cores. Measured on the SM-T110 in December 2026. The 163 % is from an earlier version of this renderer that converted video on the CPU; plain CPU drawing was about as slow.

## Install

You need:

- an SM-T110 with [Nura](https://nura.eco) (postmarketOS) 26.12 and Phosh, 32-bit (`armv7`)
- [our kernel](https://github.com/samsung-goya/android_kernel_samsung_goyawifi), with `etnaviv` and the display driver
- for video, the firmware of the video chip as `/lib/firmware/v4l-coda7542-pxa988.bin`; without it the CPU decodes
- GTK 4.24.2, which is what Nura 26.12 has: `apk list -I gtk4.0`

On the tablet:

```sh
wget https://github.com/samsung-goya/gtk4-gc1000/releases/latest/download/gtk4-gc1000.apk
sudo apk add --allow-untrusted ./gtk4-gc1000.apk
```

Then restart the tablet. `--allow-untrusted` is needed because the package is not signed; its checksum is on the [release page](https://github.com/samsung-goya/gtk4-gc1000/releases).

To check, run an app from the Console with `GSK_DEBUG=renderer`. It should say `GskEs2Renderer`.

**Remove:** `sudo apk del gtk4-gc1000`, then restart.

**After an update of GTK** apps go back to CPU drawing by themselves, as this only fits the version it was built for. Look here for a newer release.

### What it changes

Nura's own GTK stays as it is. The package adds two files:

- `/usr/lib/gtk4-gc1000/libgtk-4.so.1`, the library
- `/etc/profile.d/gtk4-gc1000.sh`, which turns it on for the session. It also tells Mesa which driver to use: `armada-drm` for the compositor, so that it can use the display together with the GPU, and `etnaviv` for apps. **On other devices with a GC1000 this part has to be changed.**

## Limits

- Blurs of content are left out, transparency of groups is applied to each part, and shadows and corners are approximate.
- Very saturated colours in HD video are slightly off: the GPU always converts video as BT.601, and the renderer can only correct what is left.
- Video that the video chip cannot decode (VP8, VP9, AV1) is still converted by the CPU.
- Phosh itself and other GTK 3 programs, and Firefox, do not use it.

`GSK_DEBUG=fallback` lists what the CPU still draws in an app.

## Build

You need `podman`, `curl` and `python3` on a PC.

```sh
./build.sh                 # makes build/gtk4-gc1000.apk
```

It downloads GTK, adds the renderer and compiles it in a container with the compiler of Nura. (Clang 23 miscompiles GTK's CSS parser at -O2.) GitHub does the same for every push; a tag such as `v4.24.2-2` makes a release.

| | |
|---|---|
| `src/gskes2renderer.c` | the renderer; the comment at the top says how it works |
| `patch.py` | adds it to GTK |
| `package/` | the settings that turn it on |
| `tools/tablet.sh` | tries a build on a tablet over SSH, compares it with CPU drawing, measures speed |

`GSK_RENDERER=es2` selects the renderer by hand.

## Licence

LGPL-2.1-or-later, like GTK. `nura.rsa.pub` is the public key of Nura's package repository, used to check the compiler that the container installs.
