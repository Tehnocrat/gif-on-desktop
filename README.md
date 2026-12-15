# gifdesktop

Have a gif on your desktop two clicks away, isn't it lovely?

<img width="270" height="272" alt="image" src="https://github.com/user-attachments/assets/3c3c921f-92da-4b0a-ba6f-cb82b86a8ab3" />

A compact click-through, always-on-top image / GIF overlay for Wayland
(KDE Plasma / KWin, sway, Hyprland, river, labwc, ...) with a small control
panel and a system tray icon.

- The controller is a tiny Qt6 Widgets window (~200px wide): pick image,
  anchor (3x3 grid), size slider (4 steps: 25 / 50 / 100 / 200 %),
  opacity slider, click-through toggle, hide-on-hover toggle. Clicking an
  anchor snaps the image flush to that edge (margins reset to 0).
  Closing it hides it to the tray; the tray menu has **Show controls**,
  **Show overlay**, **Click-through** and **Quit**.
- The visible overlay is a separate child process (`gifdesktop --overlay`)
  using `zwlr_layer_shell_v1` on the `overlay` layer (above normal and
  fullscreen windows), rendered in software into `wl_shm` buffers. No
  GTK/Qt/OpenGL needed in the overlay.
- Transparency: PNG/WebP alpha and animated GIF transparency are blended
  correctly (premultiplied ARGB8888).
- Click-through is on by default. Uncheck it to drag the image with the left
  mouse button; anchor + margins still control its position from the panel.
- Hide on hover: while the cursor is over the image it is temporarily hidden
  (animation pauses) and reappears when the cursor leaves. Wayland gives
  clients no global pointer position, so on KWin the panel loads a tiny
  script (`~/.cache/gifdesktop/pointer.js`, unloaded on Quit / replaced on
  next start) that watches `workspace.cursorPos` and pushes the pointer
  position over D-Bus (`org.gifdesktop.Pointer`). On non-KWin compositors
  the overlay falls back to polling XWayland (`libX11.so.6` /
  `XQueryPointer`, ~40 Hz). The surface's input region is untouched, so
  clicks always pass through, even while the image is hidden.
- Formats: GIF (animated, transparency), PNG, JPEG, WebP (still, via the
  system libwebp loaded at runtime), BMP, TGA, PSD, HDR, PNM/PIC natively in
  the overlay; any other format Qt6 can read (TIFF, AVIF, HEIF, JPEG XL,
  ICO/QOI, ...) is decoded by the panel and converted to
  `~/.cache/gifdesktop/converted.png`. Animated WebP is not supported.
  Unreadable files show a warning next to the file name and keep the
  previous image.

## Build

Dependencies: C/C++ compiler, `pkg-config`, `wayland-client` +
`wayland-scanner`, Qt6 Widgets/Gui/Core/DBus development files.
Fedora: `wayland-devel qt6-qtbase-devel`; Debian/Ubuntu:
`libwayland-dev qt6-base-dev`.

```sh
make
```

This produces `./gifdesktop` and a local `./gifdesktop.desktop` launcher.

## Run

Double-click `gifdesktop.desktop` in Dolphin, or:

```sh
./gifdesktop                     # restores last image/settings
./gifdesktop ~/Pictures/example.gif
```

Settings (file, size %, opacity %, anchor, margins, click-through,
hide-on-hover, visible) are stored in
`~/.config/gifondesktop/gifdesktop.conf`.

`make install` installs the binary to `~/.local/bin`, the icon to
`~/.local/share/icons/hicolor/scalable/apps` and a launcher to
`~/.local/share/applications`.

Set `GIFDESKTOP_DEBUG=1` to get pointer/hover/Script-loading diagnostics on
stderr.

## Files

- `src/main.cpp` — Qt control panel + tray icon; spawns the overlay process
  (`gifdesktop --overlay`), talks to it over stdin lines, and hosts the
  D-Bus pointer service + KWin pointer script loader
- `src/overlay.cpp` — C++17 Wayland layer-shell overlay: fullscreen
  transparent surface, `wl_shm` double buffering, bilinear scaling, GIF
  animation, pointer drag, stdin command parser (`file`, `pct`, `opacity`,
  `anchor`, `margin`, `clickthrough`, `hoverhide`, `visible`, `ptr`, `quit`)
- `vendor/stb_image.h` — image / GIF decoder (public domain / MIT, stb)
- `vendor/wlr-layer-shell-unstable-v1.xml` — protocol XML (MIT), generated
  into client bindings at build time
- `icon.svg`, `packaging/gifdesktop.desktop.in`
- `Makefile`, `README.md`

## Notes / limits

- Requires a compositor with `zwlr_layer_shell_v1`; GNOME/Mutter lacks it.
- The overlay covers one output (the one KWin assigns to the layer surface)
  and respects compositor exclusive zones (panels/docks), so anchored edges
  leave room for the panel.
- Animation timing is clock-based (frame delays from the GIF, min 10 ms).
- When "Click-through" is off, only the image rectangle takes pointer input
  (plus the whole screen while dragging), so the rest of the desktop stays
  clickable.
- Hide on hover needs KWin's scripting D-Bus interface on Plasma/KWin for
  exact pointer tracking; the XWayland fallback can be stale when the pointer
  is over native Wayland surfaces.
