# Glint

Glint is OpenGL 4.6 for [Mettle](https://github.com/The-Mettle-Project/Mettle): every core function and enum, the ARB, KHR and EXT extensions, and contexts on Linux (EGL, GLX) and Windows (WGL) for its own window, your window or no window.

Add it with mbuild:

```bash
mbuild get glint
```

```mettle
import "std/io";
import "glint/glint";

fn main() -> int32 {
  var ctx: GlintContext* = glint_open_window("Hello", 800, 600, (GlintConfig*)0);
  if (ctx == 0) { print_cstr(glint_error()); println(""); return 1; }
  var ev: GlintEvent;
  while (!glint_should_close(ctx)) {
    while (glint_poll(ctx, &ev)) {
      if (ev.kind == GLINT_EV_KEY_DOWN && ev.key == GLINT_KEY_ESCAPE) { glint_set_should_close(ctx, true); }
      if (ev.kind == GLINT_EV_RESIZE) { glViewport(0, 0, ev.w, ev.h); }
    }
    glClearColor(0.2, 0.3, 0.3, 1.0);
    glClear(GL_COLOR_BUFFER_BIT);
    glint_swap(ctx);
  }
  glint_close(ctx);
  return 0;
}
```

The API reference is in [docs/api.md](docs/api.md).

## License

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE).
