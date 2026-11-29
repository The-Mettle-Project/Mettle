# Platforms

## X11

A client for the core X11 protocol over the local Unix socket, with
MIT-MAGIC-COOKIE-1 from `$XAUTHORITY` or `~/.Xauthority`. It uses no libX11 or
xcb. Each extension is optional.

- XKEYBOARD gives detectable auto repeat. Without it, a release followed at
  once by a press at the same time counts as a repeat.
- RANDR 1.2 gives monitors and their changes. Without it the screen is one
  monitor.
- XInput 2.0 gives raw motion for `WINDOW_CURSOR_LOCKED`. Without it the pointer
  is warped to the centre and the distance reported.
- RENDER gives RGBA cursors.
- MIT-SHM 1.2 makes `window_blit` write into a memfd the server maps. Without it
  the pixels go through the socket with PutImage.

With no window manager, fullscreen and maximize resize the window directly. The
scale is Xft.dpi divided by 96 on every monitor.

Missing: XIM input methods, sending a clipboard over about 256 KB, being a drag
source and exclusive video modes.

## Wayland

A client for the Wayland wire protocol over `$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY`,
with fds passed by SCM_RIGHTS. It uses no libwayland. It needs wl_compositor,
wl_shm and xdg_wm_base, and uses wl_seat, wl_output, wl_data_device_manager,
xdg-decoration, cursor-shape-v1, fractional-scale-v1 with viewporter,
relative-pointer, pointer-constraints, text-input-v3 and xdg-activation when the
compositor offers them.

Key repeat runs in the client at the rate the compositor gives. Without
cursor-shape-v1 a built in arrow stands in. Wayland has no global window
positions, so `window_position` stays at 0,0 and `window_set_position` and
`window_warp_mouse` do nothing.

Missing: OpenGL on Wayland itself ([glint.md](glint.md)), client side frames
for a compositor without xdg-decoration, and being a drag source.

## Windows

It calls user32, gdi32, imm32 and shell32, and loads shcore and XInput at run
time. The process asks for per monitor DPI awareness v2. Gamepads use XInput 1.4
or 9.1.0 with four pads and rumble. The window class has CS_OWNDC so Glint can
make a WGL context on it.

Missing: dropped text and the enter, move and leave events during a drag, which
need an OLE drop target, transparent windows and exclusive video modes.

`mbuild wintest` runs the tests under wine on a private Xvfb with
`MBUILD_METTLE_WINDOWS` set to a Windows build of the Mettle compiler.

## Gamepads on Linux

Pads are read from `/dev/input/event*` through evdev and watched for hotplug
with inotify. A device counts as a pad when it has BTN_GAMEPAD, or a joystick
button with X and Y axes. Pads the session may not read are skipped. Rumble
uses FF_RUMBLE.

## Headless

No display. `window_inject` queues events as a backend would. It reports one
1920x1080 monitor. Gamepads still work on Linux.
