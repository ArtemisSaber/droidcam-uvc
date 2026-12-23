#!/bin/bash
# Packs the settings window and the cameras into one file that runs without installing anything.
# Usage: make appimage      with appimagetool in PATH, or APPIMAGETOOL=/path/to/appimagetool-x86_64.AppImage
#
# Nothing is downloaded. The result needs a glibc at least as new as the one on this PC, so build on
# an older distribution to share it widely.
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
tool=$(command -v "${APPIMAGETOOL:-appimagetool}") || { echo "appimagetool not found: put it in PATH or set APPIMAGETOOL"; exit 1; }
arch=$(uname -m); app=build/AppDir; out=Phone_Webcam-$arch.AppImage
rm -rf build; mkdir -p $app/usr/{bin,lib/camera,plugins}

# Left to the system: glibc, the C++ runtime, graphics drivers and X11, and libraries that must match
# what the system runs. PipeWire is one: its client library loads plugins from system folders.
system='^(ld-linux.*|linux-vdso|lib(c|m|dl|rt|pthread|resolv|stdc\+\+|gcc_s|gomp|GL|EGL|GLX|OpenGL|GLdispatch|gbm|drm|X11|X11-xcb|xcb|Xau|Xdmcp|wayland-client|fontconfig|freetype|harfbuzz|expat|z|glib-2\.0|gobject-2\.0|gio-2\.0|gmodule-2\.0|mount|blkid|ffi|dbus-1|systemd|udev|cap|com_err|keyutils|krb5|k5crypto|krb5support|gssapi_krb5|pipewire-0\.3))\.so'
bundle() {      # bundle FOLDER FILE...: copy the libraries these files need
    local to=$1 lib; shift
    for f in "$@"; do ldd "$f"; done | awk '$2 == "=>" && $3 ~ /^\// { print $3 }' | sort -u | while read -r lib; do
        [[ $(basename "$lib") =~ $system ]] || cp -Lu "$lib" "$to/"
    done
}

install -m755 -s droidcam-uvc-gui droidcam-pipewire droidcam-uvc $app/usr/bin/
install -m644 droidcam-uvc.conf $app/usr/bin/
install -Dm644 yunet/LICENSE $app/usr/share/licenses/yunet/LICENSE
qt=$(qtpaths6 --query QT_INSTALL_PLUGINS 2>/dev/null || qmake6 -query QT_INSTALL_PLUGINS 2>/dev/null || true)
[ -n "$qt" ] || qt=/usr/lib/qt6/plugins
for p in platforms/libqxcb.so platforms/libqwayland*.so imageformats/libqjpeg.so imageformats/libqsvg.so \
         iconengines/libqsvgicon.so xcbglintegrations/libqxcb-*.so wayland-shell-integration/libxdg-shell.so \
         wayland-decoration-client/*.so wayland-graphics-integration-client/libqt-plugin-wayland-egl.so \
         platforminputcontexts/libcomposeplatforminputcontextplugin.so platforminputcontexts/libibusplatforminputcontextplugin.so; do
    for f in "$qt"/$p; do [ -e "$f" ] && install -Dm755 "$f" "$app/usr/plugins/${f#"$qt"/}"; done
done
for need in platforms/libqxcb.so imageformats/libqjpeg.so; do
    [ -e "$app/usr/plugins/$need" ] || { echo "Qt plugin $need not found in $qt"; exit 1; }
done
bundle $app/usr/lib droidcam-uvc-gui $(find $app/usr/plugins -name '*.so')
bundle $app/usr/lib/camera droidcam-pipewire droidcam-uvc
printf '[Paths]\nPrefix = ..\nPlugins = plugins\n' > $app/usr/bin/qt.conf

install -m644 droidcam-uvc-gui.svg $app/droidcam-uvc-gui.svg
sed 's|^Exec=.*|Exec=droidcam-uvc-gui|; s|^Icon=.*|Icon=droidcam-uvc-gui|' droidcam-uvc-gui.desktop > $app/droidcam-uvc-gui.desktop
cat > $app/AppRun <<'RUN'
#!/bin/sh
here=${APPDIR:-$(dirname "$(readlink -f "$0")")}
export APPDIR="$here" LD_LIBRARY_PATH="$here/usr/lib"
unset QT_PLUGIN_PATH QT_QPA_PLATFORMTHEME QT_STYLE_OVERRIDE       # would load the system's Qt plugins into this Qt
exec "$here/usr/bin/droidcam-uvc-gui" --standalone "$@"
RUN
chmod 755 $app/AppRun

# An appimagetool AppImage begins with the runtime every AppImage needs; newer ones would download it.
# It is run from a copy without the AppImage marker, because AppImageLauncher catches files that have
# one, and some versions of it fail to start them.
run=()
if [ "$(head -c 10 "$tool" | tail -c 2)" = AI ]; then
    cp "$tool" build/appimagetool; chmod u+wx build/appimagetool
    printf '\0\0\0' | dd of=build/appimagetool bs=1 seek=8 conv=notrunc status=none
    head -c "$(build/appimagetool --appimage-offset)" "$tool" > build/runtime
    tool=$PWD/build/appimagetool; run=(--runtime-file "$PWD/build/runtime")
fi
ARCH=$arch "$tool" --no-appstream "${run[@]}" $app "build/$out"
# Without the marker the file still runs everywhere, and AppImageLauncher leaves it alone (see above).
printf '\0\0\0' | dd of="build/$out" bs=1 seek=8 conv=notrunc status=none
mv -f "build/$out" "$out"                 # replaced, not overwritten: the old one may be running
echo "Built $out"
