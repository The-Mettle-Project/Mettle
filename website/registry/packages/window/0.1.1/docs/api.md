# API

`import "window/window";` brings in everything below. Every name starts with
`window_`, `Window` or `WINDOW_`.

## Start and stop

| Function | Does |
|---|---|
| `window_init() -> bool` | Starts with `WINDOW_BACKEND_AUTO`, and `window_create` calls it |
| `window_init_backend(backend: int32) -> bool` | Starts with a chosen backend |
| `window_set_display(name: string)` | Names the display before starting, ":1", "wayland-1" or a socket path |
| `window_backend() -> int32` | Gives the running backend |
| `window_shutdown()` | Closes every window and the display connection |
| `window_error() -> string` | Says why the last failing call failed |
| `window_now_us() -> int64` | Reads a monotonic clock in microseconds |
| `window_sleep_ms(ms: int32)` | Sleeps |

## Windows

| Function | Does |
|---|---|
| `window_config_default(cfg: WindowConfig*)` | Fills in 800x600, centred, resizable, decorated, visible, focused and hidpi |
| `window_create(cfg: WindowConfig*) -> Window*` | Opens a window, 0 on failure, and takes 0 for the defaults |
| `window_destroy(w: Window*)` | Closes it and drops its queued events |
| `window_should_close(w) -> bool`, `window_set_should_close(w, v)` | Turns true when the user asks to close |
| `window_set_title(w, title: string)` | Sets a UTF-8 title |
| `window_size(w, &w, &h)`, `window_framebuffer_size(w, &w, &h)` | Give the logical and pixel size |
| `window_set_size(w, width, height)` | Sets the logical size |
| `window_position(w, &x, &y)`, `window_set_position(w, x, y)` | Get and set the desktop position on X11 and Win32 |
| `window_set_size_limits(w, min_w, min_h, max_w, max_h)` | Limits the size, 0 for no limit |
| `window_scale(w) -> float32` | Gives the content scale, 1.0 at 96 DPI |
| `window_show(w)`, `window_hide(w)` | Show and hide |
| `window_minimize(w)`, `window_maximize(w)`, `window_restore(w)` | Minimize, maximize and restore |
| `window_focus(w)` | Raises and focuses, which the system may refuse |
| `window_request_attention(w)` | Flashes the taskbar or sets the urgency hint |
| `window_set_fullscreen(w, mode, monitor)` | Takes `WINDOW_FULLSCREEN` or `WINDOW_WINDOWED`, with -1 for the current monitor |
| `window_focused`, `window_visible`, `window_minimized`, `window_maximized`, `window_hovered`, `window_is_fullscreen` | Give the state as a bool |
| `window_set_icon(w, rgba: uint8*, width, height)` | Sets an icon up to 1024x1024 |
| `window_blit(w, rgba: uint8*, width, height, stride) -> bool` | Shows RGBA pixels |
| `window_native(w, out: WindowNative*) -> bool` | Gives the native handles |
| `window_set_user(w, p: rawptr)`, `window_user(w) -> rawptr` | Keep a pointer of your own |

## Events

| Function | Does |
|---|---|
| `window_poll(ev: WindowEvent*) -> bool` | Takes the next event without waiting |
| `window_wait(ev, timeout_ms: int32) -> bool` | Waits up to timeout_ms, -1 for ever, and gives false on timeout |
| `window_wake()` | Wakes a waiting loop from any thread with `WINDOW_EV_WAKE` |
| `window_request_redraw(w)` | Asks for one `WINDOW_EV_REDRAW` on the next turn |
| `window_inject(ev: WindowEvent*)` | Queues an event of your own, for tests and replays |

A `WindowEvent` has `kind`, `win`, `time_us`, `key`, `scancode`, `mods`,
`repeat`, `button`, `clicks`, `x`, `y`, `dx`, `dy`, `w`, `h`, `fb_w`, `fb_h`,
`scale`, `text[64]`, `text_len`, `cursor`, `pad`, `axis`, `value`, `data` and
`data_len`. Each kind fills these fields.

| Kind | Fields |
|---|---|
| `WINDOW_EV_CLOSE` | none, the user asked to close |
| `WINDOW_EV_RESIZE` | `w`, `h` logical and `fb_w`, `fb_h` in pixels |
| `WINDOW_EV_MOVE` | `x`, `y` |
| `WINDOW_EV_FOCUS_IN`, `WINDOW_EV_FOCUS_OUT` | none |
| `WINDOW_EV_REDRAW` | none |
| `WINDOW_EV_SCALE` | `scale` |
| `WINDOW_EV_MINIMIZE`, `WINDOW_EV_MAXIMIZE`, `WINDOW_EV_RESTORE`, `WINDOW_EV_SHOWN`, `WINDOW_EV_HIDDEN` | none |
| `WINDOW_EV_KEY_DOWN`, `WINDOW_EV_KEY_UP` | `key`, `scancode`, `mods`, `repeat` |
| `WINDOW_EV_TEXT` | UTF-8 in `text`, `text_len` |
| `WINDOW_EV_PREEDIT` | `text`, `text_len`, `cursor` |
| `WINDOW_EV_MOUSE_MOVE` | `x`, `y`, `dx`, `dy` |
| `WINDOW_EV_MOUSE_DOWN`, `WINDOW_EV_MOUSE_UP` | `button`, `clicks`, `x`, `y` |
| `WINDOW_EV_SCROLL` | wheel steps in `dx`, `dy` |
| `WINDOW_EV_MOUSE_ENTER`, `WINDOW_EV_MOUSE_LEAVE` | none |
| `WINDOW_EV_RAW_MOTION` | `dx`, `dy` while the cursor is locked |
| `WINDOW_EV_DROP_ENTER`, `WINDOW_EV_DROP_MOVE`, `WINDOW_EV_DROP_LEAVE` | `x`, `y` |
| `WINDOW_EV_DROP_FILES`, `WINDOW_EV_DROP_TEXT` | `data`, `data_len` |
| `WINDOW_EV_CLIPBOARD` | none, another program took the clipboard |
| `WINDOW_EV_GAMEPAD_ADDED`, `WINDOW_EV_GAMEPAD_REMOVED` | `pad` |
| `WINDOW_EV_GAMEPAD_DOWN`, `WINDOW_EV_GAMEPAD_UP` | `pad`, `button` |
| `WINDOW_EV_GAMEPAD_AXIS` | `pad`, `axis`, `value` |
| `WINDOW_EV_MONITORS` | none, the monitor list changed |
| `WINDOW_EV_WAKE` | none, `window_wake` was called |
| `WINDOW_EV_QUIT` | none, the display connection was lost and every window also gets CLOSE |

## Keyboard

| Function | Does |
|---|---|
| `window_key_down(w, scancode) -> bool` | Says whether a physical key is held |
| `window_key_down_layout(w, key) -> bool` | Says whether a layout key is held |
| `window_mods(w) -> int32` | Gives `WINDOW_MOD_SHIFT`, `_CTRL`, `_ALT`, `_SUPER`, `_CAPS_LOCK`, `_NUM_LOCK` and `_ALTGR` bits |
| `window_text_input(w, on: bool)` | Turns text and the IME on or off, on to start with |
| `window_text_input_rect(w, x, y, width, height)` | Tells the IME where the text cursor is |
| `window_key_name(key) -> string` | Names a key, "A", "Enter" or "Left Shift" |

The key codes are USB HID usages named `WINDOW_KEY_A` to `WINDOW_KEY_Z`, `WINDOW_KEY_0` to `WINDOW_KEY_9`, `WINDOW_KEY_F1` to `WINDOW_KEY_F24`, and the rest of the keyboard by name, such as `ENTER`, `ESCAPE`, `LEFT_SHIFT`, `KP_ENTER` and `VOLUME_UP`. The full list is in `src/core/keys.mettle`.

Backends and tools also use `window_evdev_to_key`, `window_keysym_to_key`,
`window_keysym_to_ucs`, `window_ucs_to_keysym`, `window_keysym_is_dead`,
`window_dead_compose` and `window_dead_spacing`.

## Mouse and cursor

| Function | Does |
|---|---|
| `window_mouse_position(w, &x, &y)` | Gives the logical position |
| `window_mouse_down(w, button) -> bool` | Takes `WINDOW_BUTTON_LEFT`, `_MIDDLE`, `_RIGHT`, `_X1` or `_X2` |
| `window_warp_mouse(w, x, y)` | Moves the pointer on X11 and Win32 |
| `window_set_cursor(w, shape)` | Takes `WINDOW_CURSOR_ARROW`, `_TEXT`, `_HAND`, `_CROSSHAIR`, `_WAIT`, `_RESIZE_EW`, `_RESIZE_NS`, `_RESIZE_NWSE`, `_RESIZE_NESW`, `_MOVE` or `_NOT_ALLOWED` |
| `window_set_cursor_image(w, rgba, width, height, hx, hy) -> bool` | Sets a cursor up to 256x256 |
| `window_set_cursor_mode(w, mode)`, `window_cursor_mode(w)` | Take `WINDOW_CURSOR_NORMAL`, `_HIDDEN`, `_LOCKED` or `_CONFINED` |
| `window_set_double_click_time(us: int64)` | Sets the double click time, 400 ms to start with |

## Clipboard

| Function | Does |
|---|---|
| `window_clipboard_set(w, text: string)` | Copies UTF-8 text |
| `window_clipboard_get(w) -> string` | Pastes, "" when empty, and you free it with `free(s.chars)` |
| `window_uri_list_to_paths(s, n, out) -> int64` | Turns a text/uri-list into paths, as drops do |

## Monitors

| Function | Does |
|---|---|
| `window_monitor_count() -> int32` | Counts the monitors |
| `window_monitor(i, out: WindowMonitor*) -> bool` | Copies monitor i |
| `window_monitor_of(w) -> int32` | Gives the monitor holding most of the window |

A `WindowMonitor` has `x`, `y`, `w`, `h`, `work_x`, `work_y`, `work_w`,
`work_h`, `mm_w`, `mm_h`, `refresh_mhz`, `scale`, `primary`, `name[64]`,
`name_len` and `id`.

## Gamepads

| Function | Does |
|---|---|
| `window_gamepad_count() -> int32` | Counts the connected pads |
| `window_gamepad_connected(pad) -> bool` | Says whether a pad is connected |
| `window_gamepad_name(pad) -> string` | Gives its name |
| `window_gamepad_button(pad, button) -> bool` | Takes `WINDOW_PAD_SOUTH`, `_EAST`, `_WEST`, `_NORTH`, `_BACK`, `_GUIDE`, `_START`, `_LEFT_STICK`, `_RIGHT_STICK`, `_LEFT_SHOULDER`, `_RIGHT_SHOULDER`, `_DPAD_UP`, `_DPAD_DOWN`, `_DPAD_LEFT`, `_DPAD_RIGHT` or `_MISC` |
| `window_gamepad_axis(pad, axis) -> float32` | Takes `WINDOW_AXIS_LEFT_X`, `_LEFT_Y`, `_RIGHT_X`, `_RIGHT_Y`, `_LEFT_TRIGGER` or `_RIGHT_TRIGGER` |
| `window_gamepad_rumble(pad, low, high, ms) -> bool` | Runs the two motors at strengths from 0 to 1 |
| `window_gamepad_guid(pad, out: uint8*)` | Writes 32 hex digits and a NUL, as in mapping files |
| `window_gamepad_add_mappings(text: string) -> int32` | Adds SDL_GameControllerDB lines and gives how many it added |

## Native handles

A `WindowNative` has `backend`, `x11_window`, `x11_visual`, `x11_screen`,
`display_name[64]` with the X11 display nul terminated, `wl_display`, which is
always 0, `wl_surface_id`, `hwnd` and `hinstance`.
