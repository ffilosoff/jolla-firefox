# Desktop Firefox on Sailfish OS (native Wayland window)

The official Mozilla linux-aarch64 build of Firefox, running as a **regular Sailfish window**:
no container, no nested compositor, no root. Touch, mouse and the Sailfish on-screen keyboard
work.

Tested on: Jolla Phone (jp2601), Sailfish OS 5.2.0.22, Firefox 161.0, December 2026.

## Install

```sh
sh ~/Projects/sailfish-firefox/install.sh          # or: sh install.sh <firefox-version>
```

Everything goes to `~/opt`; nothing is written to the system. Re-running is safe.
Start it from the "Firefox (desktop)" app-grid icon or with `~/opt/firefox-run.sh [url]`.

Uninstall: `rm -rf ~/opt/firefox ~/opt/firefox-libs ~/opt/firefox-profile ~/opt/wlshim ~/opt/immaliit ~/opt/devroot ~/opt/firefox-run.sh ~/.local/share/applications/firefox-desktop.desktop`

## What goes where

| Path | Contents |
|---|---|
| `~/opt/firefox` | Firefox from Mozilla (linux-aarch64), SHA-256 checked against Mozilla's `SHA256SUMS` |
| `~/opt/firefox-libs` | GTK3, X11/xcb, cairo/pango from Debian 13 (~20 MB) |
| `~/opt/wlshim/wlshim.so` | Wayland compatibility shim (`LD_PRELOAD`), source `wlshim.c` |
| `~/opt/immaliit/im-maliit.so` | GTK input-method module for the on-screen keyboard, source `im-maliit.c` |
| `~/opt/devroot` | GTK/GLib headers (only needed to compile the two libraries above) |
| `~/opt/firefox-profile` | Firefox profile, settings in `user.js` |
| `~/opt/dl` | download cache (Firefox tarball, Debian `.deb` files) |
| `~/opt/logs` | logs of debug runs |

## Integrity checks

- **Firefox**: the tarball's SHA-256 is compared with `SHA256SUMS` from archive.mozilla.org (HTTPS).
- **Debian packages**: `Packages.xz` is checked against the hash in `dists/trixie/InRelease`, and every
  `.deb` against the SHA-256 in `Packages.xz` (HTTPS). The GPG signature of `InRelease` is **not**
  verified (no Debian keys on the device).
- Why Debian 13: it ships glibc 2.41, the same as Sailfish 5.2, so its libraries are compatible.

## Log: what was in the way and how it was solved

1. **No GTK3 and no libX11.** Firefox links against them even under Wayland. They come from Debian
   (`fetchlibs.py`: loop `ldd` → package name → download → unpack only the `.so` files).
2. **`cairo_xlib_surface_get_display` not found.** Sailfish's cairo is built without X11, which
   Debian's GTK3 requires. Cairo, pango and harfbuzz are taken from Debian too (`--force`).
3. **Crash in `nsWaylandDisplay::Init`** ("We're missing compositor interface!"). Found with gdb from
   Debian plus Mozilla's symbolication server. Firefox requires `wl_compositor` ≥ v4
   (`damage_buffer`); the Sailfish compositor (lipstick, QtWayland 5.6) offers v3.
   → `wlshim` advertises v4, binds v3, and turns `damage_buffer` into `damage` of the whole surface.
   All four libwayland request functions are intercepted (Firefox also uses the old ones).
4. **Empty page area.** Firefox draws the whole window into a child surface (`wl_subsurface`,
   desync mode); the compositor applies its frames only when the parent commits.
   → `wlshim` commits the parent after every commit of the child surface.
5. **Window wider than the screen.** Firefox's minimum width × scale 2.5 > 1032 px.
   → `layout.css.devPixelsPerPx = 2.0` in `user.js`.
6. **No response to touch or mouse** (the main problem). The protocol log (`WAYLAND_DEBUG=client`)
   showed that the Sailfish compositor sends input events only to the **last** created
   `wl_touch`/`wl_pointer`/`wl_keyboard`. GTK creates its objects first and Firefox its own later,
   so GTK (which turns touches into clicks) received nothing. A bare GTK window has a single object
   and worked fine, which pointed to the cause.
   → `wlshim` mirrors events of secondary objects into the primary (GTK) one when the primary does
   not get them itself, and redirects events from the child surface to its parent.
7. **On-screen keyboard.** Sailfish has no Wayland text-input protocol for non-Qt apps; the Maliit
   keyboard talks to applications over D-Bus (peer-to-peer socket `org.maliit.server`).
   → `im-maliit.so`, a GTK input-method module: focus in a text field →
   `activateContext` / `updateWidgetInformation` / `showInputMethod`; the server sends
   `commitString` / `updatePreedit` / `keyEvent` (Backspace, Enter, arrows → synthetic GDK keys).
   Enabled with `GTK_IM_MODULE=maliit`.
8. **Menu items (≡ and context menus) could not be tapped.** Three causes at once, all in the
   compositor:
   - for a touch on a menu it sends no `wl_touch.up`, so Firefox saw a long press and opened the
     context menu. → `wlshim` adds the `up` after 80 ms (not in the same dispatch as `down`,
     otherwise Firefox loses it);
   - Firefox's own touch handler closed the menu as soon as it saw the touch on it.
     → touches of the secondary object go to GTK only (`WLSHIM_SECONDARY_SILENT=touch`, the default);
   - before a touch on a menu the compositor moves keyboard focus from the window to the menu; GTK
     reports "window lost focus" and Firefox closes all menus. → focus moving between the window and
     its own menu is hidden (`leave` is held back for 50 ms while a menu is open).
   Found by comparing real touches with synthetic ones (`WLSHIM_FAKETAP="p:x,y"`,
   `WLSHIM_FAKETAP_VIA=secondary`) and the `MOZ_LOG="Widget:5,WidgetPopup:5"` log (`CheckForRollup`).
9. No GPU: desktop Firefox cannot use the Android drivers (libhybris) → software rendering
   (`gfx.webrender.software`).

## Debugging

| Variable | Effect |
|---|---|
| `WLSHIM_DEBUG=1` | shim log (binds, subsurfaces, roles of input objects, touches) |
| `WAYLAND_DEBUG=client` | full libwayland protocol log |
| `MOZ_LOG="Widget:5"` | Firefox widget log (`OnTouchEvent`, windows, popups) |
| `IM_MALIIT_DEBUG=1` | keyboard module log (all D-Bus calls) |
| `WLSHIM_FAKETAP="x,y;x,y"` | synthetic taps into GTK (surface coordinates) after `WLSHIM_FAKETAP_DELAY` s, one every 4 s — testing without fingers |
| `WLSHIM_FAKETAP="p:x,y"` | the same inside the most recently opened menu |
| `WLSHIM_FAKETAP_VIA=secondary` | deliver synthetic taps the way real ones arrive (through Firefox's object), including the focus move to the menu |
| `WLSHIM_FAKETAP_HOLD=ms` | how long the synthetic finger is held (default 80) |
| `WLSHIM_SECONDARY_SILENT=touch\|all\|none` | which events of secondary objects are not given to the app itself (default touch) |
| `WLSHIM_NO_MIRROR=1`, `WLSHIM_NO_PARENT_COMMIT=1`, `WLSHIM_NO_INPUT_REDIRECT=1`, `WLSHIM_NO_POPUP_TAP=1`, `WLSHIM_NO_MENU_FOCUS_FIX=1` | turn off individual workarounds |

`gtkinput.py` opens a GTK window with a button and prints every GTK event (input test without Firefox).
Crash stack without symbols: addresses → offsets in `libxul.so` → build-id → the
`https://symbolication.services.mozilla.com/symbolicate/v5` API.

## Known issues

- Scrolling a long menu with a finger does not work (a touch on a menu becomes a tap).
- The keyboard covers the bottom of the window: the window does not shrink yet when it appears.
- No hardware acceleration; video is heavy.

## License

MIT, see [LICENSE](LICENSE). This covers the scripts and sources in this repository only; Firefox and
the Debian libraries it downloads keep their own licenses (MPL 2.0, LGPL, etc.).
