# OpenGL with Glint

Glint makes the GL context on a window from this library.
[examples/glint_triangle](../examples/glint_triangle) is a whole program.

```mettle
var gcfg: GlintConfig = glint_config();
var cfg: WindowConfig;
window_config_default(&cfg);
var visual: int64 = 0;
var depth: int32 = 0;
if (glint_x11_visual(&gcfg, &visual, &depth)) {
  cfg.gl_visual = visual;
  cfg.gl_depth = depth;
}
var win: Window* = window_create(&cfg);

var n: WindowNative;
window_native(win, &n);
var handle: int64 = n.x11_window;
if (n.backend == WINDOW_BACKEND_WIN32) {
  handle = n.hwnd;
}
var ctx: GlintContext* = glint_open_existing(handle, &gcfg);
```

Each frame calls `glViewport(0, 0, fb_w, fb_h)` with the size from
`WINDOW_EV_RESIZE` or `window_framebuffer_size`, draws, and calls
`glint_swap(ctx)`. Call `glint_close(ctx)` before `window_destroy(win)`.

Glint opens its own connection to the X server named by `DISPLAY`. After
`window_set_display`, give Glint the same display.

## Wayland

Mesa's EGL needs a libwayland `wl_display*` and a `wl_egl_window`, and this
library has no libwayland objects. GL on Wayland goes through XWayland: the AUTO
backend picks X11 when `DISPLAY` is set. `window_blit` works on Wayland itself.
