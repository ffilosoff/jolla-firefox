#!/bin/sh
# Desktop Firefox as a native Wayland window on Sailfish OS 5.2 (Jolla Phone, aarch64).
# Everything goes to ~/opt; no root, nothing installed into the system.
# Re-running is safe: finished steps are skipped. See README.md for the why of each step.
#
#   sh install.sh [firefox-version]        (default 161.0)
set -e
VER=${1:-161.0}
SRC=$(cd "$(dirname "$0")" && pwd)
OPT=${OPT:-$HOME/opt}            # install root (override to test elsewhere)
DL=${DL:-$HOME/opt/dl}           # download cache
FF=$OPT/firefox
LIBS=$OPT/firefox-libs/lib
DEV=$OPT/devroot
PY="python3 -I $SRC/fetchlibs.py"
step() { printf '\n=== %s\n' "$*"; }
mkdir -p "$DL" "$OPT/logs" "$LIBS"

step "1. Firefox $VER (Mozilla linux-aarch64 build, SHA-256 from Mozilla's SHA256SUMS)"
if [ "$(grep '^Version=' "$FF/application.ini" 2>/dev/null)" != "Version=$VER" ]; then
    T=firefox-$VER.tar.xz
    B=https://archive.mozilla.org/pub/firefox/releases/$VER
    if [ ! -f "$DL/$T" ]; then
        curl -fL -o "$DL/$T.part" "$B/linux-aarch64/en-US/$T"
        mv "$DL/$T.part" "$DL/$T"
    fi
    WANT=$(curl -fsL "$B/SHA256SUMS" | grep " linux-aarch64/en-US/$T\$" | cut -d' ' -f1)
    GOT=$(sha256sum "$DL/$T" | cut -d' ' -f1)
    [ -n "$WANT" ] && [ "$WANT" = "$GOT" ] || { echo "SHA-256 mismatch: $GOT vs $WANT"; rm -f "$DL/$T"; exit 1; }
    echo "checksum ok $GOT"
    rm -rf "$FF"
    python3 -I -c "import tarfile,sys; tarfile.open(sys.argv[1]).extractall(sys.argv[2], filter='data')" "$DL/$T" "$OPT"
else
    echo "already installed"
fi

step "2. GTK3/X11 client libraries from Debian 13 trixie arm64 (same glibc 2.41)"
# Sailfish's cairo has no X11 backend that Debian's GTK3 needs -> take cairo/pango from Debian too
$PY --force "$LIBS" libcairo2 libcairo-gobject2 libpangocairo-1.0-0 libpango-1.0-0 libpangoft2-1.0-0 libharfbuzz0b
$PY "$LIBS" "$FF/libxul.so" "$FF/libmozgtk.so" "$FF/firefox-bin"
L=$OPT/firefox-libs/usr/lib/aarch64-linux-gnu/gdk-pixbuf-2.0
LD_LIBRARY_PATH=$LIBS "$L/gdk-pixbuf-query-loaders" "$L"/2.10.0/loaders/*.so > "$OPT/firefox-libs/loaders.cache" 2>/dev/null
echo "pixbuf loaders: $(grep -c '^"/' "$OPT/firefox-libs/loaders.cache")"

step "3. Development headers (only to compile the two small libraries below)"
if [ ! -f "$DEV/include/gtk-3.0/gtk/gtk.h" ] || [ ! -f "$DEV/include/glib-2.0/glib.h" ]; then
    $PY --headers "$DEV" libgtk-3-dev libgio-2.0-dev libpango1.0-dev libcairo2-dev libgdk-pixbuf-2.0-dev \
        libharfbuzz-dev libatk1.0-dev libfreetype-dev libfribidi-dev libpixman-1-dev libfontconfig-dev \
        libpng-dev zlib1g-dev libepoxy-dev libx11-dev x11proto-dev libxrender-dev libxext-dev \
        libwayland-dev libxkbcommon-dev
else
    echo "already there"
fi

step "4. wlshim.so - Wayland compatibility shim (LD_PRELOAD)"
mkdir -p "$OPT/wlshim"
# build to a temp file + rename: a running Firefox keeps its mapped copy and does not crash
gcc -shared -fPIC -O2 -Wall -o "$OPT/wlshim/wlshim.so.new" "$SRC/wlshim.c" -ldl -lpthread
mv -f "$OPT/wlshim/wlshim.so.new" "$OPT/wlshim/wlshim.so"
echo "built $OPT/wlshim/wlshim.so"

step "5. im-maliit.so - GTK input method for the Sailfish on-screen keyboard"
mkdir -p "$OPT/immaliit"
I="-I$DEV/include/gtk-3.0 -I$DEV/include/glib-2.0 -I$DEV/lib/aarch64-linux-gnu/glib-2.0/include
   -I$DEV/include/gio-unix-2.0 -I$DEV/include/pango-1.0 -I$DEV/include/cairo -I$DEV/include/gdk-pixbuf-2.0
   -I$DEV/include/harfbuzz -I$DEV/include/atk-1.0 -I$DEV/include/freetype2 -I$DEV/include/fribidi
   -I$DEV/include/pixman-1"
# shellcheck disable=SC2086
gcc -shared -fPIC -O2 -Wall -Wno-deprecated-declarations -o "$OPT/immaliit/im-maliit.so.new" "$SRC/im-maliit.c" $I \
    "$LIBS/libgtk-3.so.0" "$LIBS/libgdk-3.so.0" "$LIBS/libpango-1.0.so.0" \
    /usr/lib64/libgio-2.0.so.0 /usr/lib64/libgobject-2.0.so.0 /usr/lib64/libglib-2.0.so.0
mv -f "$OPT/immaliit/im-maliit.so.new" "$OPT/immaliit/im-maliit.so"
printf '"%s"\n"maliit" "Maliit (Sailfish OS keyboard)" "gtk30" "" "*"\n' \
    "$OPT/immaliit/im-maliit.so" > "$OPT/immaliit/immodules.cache"
echo "built $OPT/immaliit/im-maliit.so"

step "6. Profile, launcher script, app-grid icon"
mkdir -p "$OPT/firefox-profile"
cp "$SRC/user.js" "$OPT/firefox-profile/user.js"
# bake the install root into the launcher and the icon (they must work without $OPT set)
sed "s|^OPT=\"\${OPT:-\$HOME/opt}\"|OPT=\"\${OPT:-$OPT}\"|" "$SRC/firefox-run.sh" > "$OPT/firefox-run.sh"
chmod +x "$OPT/firefox-run.sh"
mkdir -p "$HOME/.local/share/applications"
sed "s|/home/defaultuser/opt|$OPT|g" "$SRC/firefox-desktop.desktop" \
    > "$HOME/.local/share/applications/firefox-desktop.desktop"
echo "done. Start: Firefox (desktop) in the app grid, or $OPT/firefox-run.sh [url]"
