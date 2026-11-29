# window

Windows, keyboard, mouse, clipboard and gamepads for [Mettle](https://github.com/Lex-Dellimere) on X11, Wayland and Win32, with no C or system library underneath on Linux.

Add it with mbuild:

```bash
mbuild get window
```

```mettle
import "window/window";

fn main() -> int32 {
  var cfg: WindowConfig;
  window_config_default(&cfg);
  cfg.title = "Hello";
  var win: Window* = window_create(&cfg);
  if (win == 0) {
    return 1;
  }
  var ev: WindowEvent;
  while (!window_should_close(win)) {
    while (window_poll(&ev)) {
      if (ev.kind == WINDOW_EV_KEY_DOWN && ev.key == WINDOW_KEY_ESCAPE) {
        window_set_should_close(win, true);
      }
    }
  }
  window_destroy(win);
  window_shutdown();
  return 0;
}
```

API reference: [docs/api.md](docs/api.md). Guides: [docs/guide.md](docs/guide.md), [docs/platforms.md](docs/platforms.md), [docs/glint.md](docs/glint.md).

## License

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE).
