# Experimental Kaffeine AppImage

Download both `Kaffeine-Wayland-x86_64.AppImage.part00` and
`Kaffeine-Wayland-x86_64.AppImage.part01` to the same directory. In that
directory, run:

```sh
cat Kaffeine-Wayland-x86_64.AppImage.part00 Kaffeine-Wayland-x86_64.AppImage.part01 > Kaffeine-Wayland-x86_64.AppImage
echo '4c7cdaa316100bd3f8c8f7ac01f5cffe9545ab8a0e2c5f9e049e5598d0abed2b  Kaffeine-Wayland-x86_64.AppImage' | sha256sum -c
chmod +x Kaffeine-Wayland-x86_64.AppImage
./Kaffeine-Wayland-x86_64.AppImage
```

This updated build bundles Qt SVG plugins and isolates Qt's plugin paths to
avoid loading incompatible system plugins. If FUSE is unavailable, run with
`--appimage-extract-and-run`. This x86_64
build uses native Wayland software rendering and also supports X11. DVB tuner
hardware, recordings, and desktop audio have not been verified.

When using a portable `.home` directory, the launcher copies the desktop's
`kdeglobals` into the portable configuration directory if it exists and the
portable copy is absent. Existing portable settings are never overwritten.
The copied settings are independent; subsequent desktop changes are not synced.
The launcher's source is `AppRun.sh` in this directory.
