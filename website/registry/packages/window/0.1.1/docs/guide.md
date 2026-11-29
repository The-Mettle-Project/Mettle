# Guide

## Starting

`window_create` starts the library on its first call. To pick a backend, call
`window_init_backend` first with `WINDOW_BACKEND_X11`, `WINDOW_BACKEND_WAYLAND`,
`WINDOW_BACKEND_WIN32` or `WINDOW_BACKEND_HEADLESS`.

`WINDOW_BACKEND_AUTO` uses Win32 on Windows. On Linux it uses the backend named
by the `WINDOW_BACKEND` environment variable (x11, wayland or headless), else
X11 when `DISPLAY` is set, else Wayland. A call that can fail returns 0 or
false and `window_error()` says why.

`window_set_display(":1")` or `window_set_display("wayland-1")` names the
display in place of `DISPLAY` or `WAYLAND_DISPLAY`.

## Windows

Fill a `WindowConfig` with `window_config_default` and change what you need.
Sizes are logical: an 800x600 window at scale 2 covers 1600x1200 pixels.
`window_size` gives the logical size, `window_framebuffer_size` the pixel size
for `glViewport`, and `window_scale` the ratio. Mouse positions are logical.

## The event loop

A game polls every frame.

```mettle
while (!window_should_close(win)) {
  while (window_poll(&ev)) {
    handle(&ev);
  }
  draw();
}
```

An app sleeps until an event arrives.

```mettle
while (!window_should_close(win)) {
  if (window_wait(&ev, -1)) {
    handle(&ev);
  }
}
```

`window_wait(&ev, ms)` waits at most `ms` milliseconds. `window_wake()` wakes a
waiting loop from another thread with `WINDOW_EV_WAKE`.
`window_request_redraw(win)` queues one `WINDOW_EV_REDRAW` however often it is
called. The fields each event kind fills are listed in [api.md](api.md).

## Keyboard

A key event carries two `WINDOW_KEY_` codes in USB HID numbering. `scancode` is
where the key sits, for game controls. `key` is what the layout says it is,
for shortcuts such as Ctrl+Z. `window_key_down(win, scancode)` tells whether a
key is held. When a window loses focus every held key gets a key up.

Typed text arrives as `WINDOW_EV_TEXT` with UTF-8 in `text`, dead keys already
combined. Ctrl and Alt shortcuts type nothing. With an IME, `WINDOW_EV_PREEDIT`
carries the text being composed and `cursor` as a byte offset into it, and
`window_text_input_rect` places the candidate window.

## Mouse

`window_set_cursor_mode` takes `WINDOW_CURSOR_NORMAL`, `_HIDDEN`, `_LOCKED` or
`_CONFINED`. Locked hides the cursor, holds it in the window and sends
`WINDOW_EV_RAW_MOTION` with unaccelerated motion, for mouse look.
`window_set_cursor` picks a shape and `window_set_cursor_image` takes RGBA
pixels.

## Gamepads

Pads are numbered 0 to 15 and keep their number while connected. Pads already
plugged in at start arrive as `WINDOW_EV_GAMEPAD_ADDED`. Buttons are named by
place: `WINDOW_PAD_SOUTH` is A on an Xbox pad and Cross on a PlayStation pad.
Sticks run from -1 to 1 with down and right positive, triggers from 0 to 1.

Pads that follow the Linux gamepad layout work as they are. Others need
SDL_GameControllerDB mappings.

```mettle
window_gamepad_add_mappings(import_str "gamecontrollerdb.txt");
```

## Clipboard and drops

`window_clipboard_set(win, "text")` copies and `window_clipboard_get(win)`
pastes. Free the result with `free(s.chars)`. A drop gives
`WINDOW_EV_DROP_FILES` with local paths in `data`, one a line, or
`WINDOW_EV_DROP_TEXT`. `data` stays valid until the next `window_poll` or
`window_wait`.

## Monitors and drawing

`window_monitor_count` and `window_monitor(i, &m)` give position, size, work
area, size in millimetres, refresh rate in millihertz and scale of each
monitor. `window_set_fullscreen(win, WINDOW_FULLSCREEN, i)` covers monitor `i`
with a borderless window, -1 for the window's own monitor.

`window_blit(win, rgba, w, h, stride)` shows RGBA pixels, top row first. Draw at
the framebuffer size for sharp pixels on HiDPI screens.
`window_native(win, &n)` gives the native handles, see [glint.md](glint.md)
for OpenGL.
