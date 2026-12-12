# Experimental Kaffeine AppImage

Download both `Kaffeine-Wayland-x86_64.AppImage.part00` and
`Kaffeine-Wayland-x86_64.AppImage.part01` to the same directory. In that
directory, run:

```sh
cat Kaffeine-Wayland-x86_64.AppImage.part00 Kaffeine-Wayland-x86_64.AppImage.part01 > Kaffeine-Wayland-x86_64.AppImage
echo 'e3cb83124c7cdda838a38e8810d73a2ddb4c668b976101c82502d157e5c2577f  Kaffeine-Wayland-x86_64.AppImage' | sha256sum -c
chmod +x Kaffeine-Wayland-x86_64.AppImage
./Kaffeine-Wayland-x86_64.AppImage
```

This updated build bundles Qt SVG plugins and isolates Qt's plugin paths to
avoid loading incompatible system plugins. If FUSE is unavailable, run with
`--appimage-extract-and-run`. This x86_64
build uses native Wayland software rendering and also supports X11. DVB tuner
hardware, recordings, and desktop audio have not been verified.
