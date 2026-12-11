# Experimental Kaffeine AppImage

Download both `Kaffeine-Wayland-x86_64.AppImage.part00` and
`Kaffeine-Wayland-x86_64.AppImage.part01` to the same directory. In that
directory, run:

```sh
cat Kaffeine-Wayland-x86_64.AppImage.part00 Kaffeine-Wayland-x86_64.AppImage.part01 > Kaffeine-Wayland-x86_64.AppImage
echo '9bec6093e69278c4bf72c9fe4cb5535bc8666d40f06972989ea3c7024f24a4a8  Kaffeine-Wayland-x86_64.AppImage' | sha256sum -c
chmod +x Kaffeine-Wayland-x86_64.AppImage
./Kaffeine-Wayland-x86_64.AppImage
```

If FUSE is unavailable, run with `--appimage-extract-and-run`. This x86_64
build uses native Wayland software rendering and also supports X11. DVB tuner
hardware, recordings, and desktop audio have not been verified.
