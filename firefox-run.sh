#!/bin/sh
# Desktop Firefox (Mozilla linux-aarch64 build) as a native Wayland window on Sailfish OS.
# GTK3 & X11 client libs come from Debian trixie in $OPT/firefox-libs (see fetchlibs.py in the repo).
# install.sh replaces the default below with the install root it used.
OPT="${OPT:-$HOME/opt}"
export LD_LIBRARY_PATH="$OPT/firefox-libs/lib"
export GDK_PIXBUF_MODULE_FILE="$OPT/firefox-libs/loaders.cache"
export XDG_DATA_DIRS="$OPT/firefox-libs/usr/share:/usr/share"
export MOZ_ENABLE_WAYLAND=1 GDK_BACKEND=wayland MOZ_CRASHREPORTER_DISABLE=1
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-../../display/wayland-0}"
# on-screen keyboard: GTK input-method module talking to the Sailfish Maliit server
export GTK_IM_MODULE=maliit GTK_IM_MODULE_FILE="$OPT/immaliit/immodules.cache"
# Sailfish lipstick offers wl_compositor v3, Firefox needs v4 (and more): see wlshim.c
export LD_PRELOAD="$OPT/wlshim/wlshim.so"
exec "$OPT/firefox/firefox" --no-remote --profile "$OPT/firefox-profile" "$@"
