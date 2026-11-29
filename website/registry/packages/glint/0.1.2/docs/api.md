# Glint API

`import "glint/glint"` gives everything below except the math, which is `import "glint/glint_math"`. Glint names start with `glint_`, `Glint` or `GLINT_`; GL keeps its own (`glClear`, `GL_TRIANGLES`).

## GL types

| GL | Mettle |
|----|--------|
| `GLenum`, `GLbitfield`, `GLuint` | `uint32` |
| `GLint`, `GLsizei` | `int32` |
| `GLboolean` | `uint8` (`(uint8)0` for `GL_FALSE`) |
| `GLfloat`, `GLdouble` | `float32`, `float64` |
| `GLintptr`, `GLsizeiptr`, `GLint64` | `int64` |
| `const GLchar*` | `cstring` |
| `void*`, `GLsync` | `rawptr` |

A `GLint` parameter that takes an enum needs a cast: `(int32)GL_LINEAR`. In Mettle strings write `{{` for a literal GLSL brace.

## Contexts

| Function | What it does |
|----------|--------------|
| `glint_config() -> GlintConfig` | The default settings. |
| `glint_open_window(title: string, w, h: int32, cfg: GlintConfig*) -> GlintContext*` | A new window with a current context. |
| `glint_open_existing(handle: int64, cfg) -> GlintContext*` | A context on your window (X11 window id or HWND); your program keeps its events. |
| `glint_open_headless(w, h: int32, cfg) -> GlintContext*` | No window; draws into an off-screen framebuffer. |
| `glint_open_shared(parent, w, h) -> GlintContext*` | An off-screen context sharing objects with `parent`, drawing into the texture `glint_color_texture(ctx)`. |
| `glint_x11_visual(cfg, &visual_id: int64, &depth: int32) -> bool` | Linux: the visual and depth for your own window before `glint_open_existing`. False on Windows. |
| `glint_close(ctx)` | Frees the context and the window Glint made. |
| `glint_make_current(ctx) -> bool` | Makes the context current on this thread. |
| `glint_swap(ctx) -> bool` | Shows the frame. False if the swap failed. |
| `glint_swap_damage(ctx, rects: int32*, n) -> bool` | Shows the frame, telling the system that only `n` rectangles (x, y, w, h from the top-left) changed. False when it swapped the whole frame. |
| `glint_buffer_age(ctx) -> int32` | Frames since the back buffer was drawn; 0 is unknown. Always 0 on WGL. |
| `glint_set_vsync(ctx, n: int32) -> bool` | 1 waits for vblank, 0 does not. |
| `glint_resize(ctx, w, h) -> bool` | Resizes an own window or a headless framebuffer; records the size of an existing window. |
| `glint_set_title(ctx, title: string)` | Own window only. |
| `glint_context_lost(ctx) -> bool` | True after a failed swap, a GPU reset (`robust`) or the loss of the X server; close the context and make a new one. |
| `glint_width(ctx)`, `glint_height(ctx)` | Drawable size. |
| `glint_gl_version(ctx) -> int32` | Major times 10 plus minor (46). |
| `glint_backend_name(ctx) -> string` | `"EGL"`, `"GLX"` or `"WGL"`. |
| `glint_framebuffer(ctx) -> uint32` | The framebuffer for "the screen": 0 for windows, the off-screen one when headless. |
| `glint_has_ext(name: string) -> bool` | Whether the current context has the extension. Check it before calling an extension function. |
| `glint_error() -> cstring` | Why the last call failed. |
| `glint_getproc(name: cstring) -> int64` | The address of any GL function, 0 if unknown. |
| `glint_time() -> float64` | Seconds from a fixed point. |
| `glint_screen_size(&w, &h) -> bool` | The screen size (the work area on Windows). |

`GlintConfig` fields: `major`, `minor` (lowest accepted, default 3.3), `want_major`, `want_minor` (tried first, default 4.6), `debug`, `robust`, `vsync`, `depth_bits`, `stencil_bits`, `samples`, `srgb`, `resizable`, `visible`, `backend` (`GLINT_BACKEND_AUTO`, `_EGL`, `_GLX`, `_WGL`), `place` with `x`, `y`.
With `robust`, `ctx->robust_ctx` says whether the driver gave a robust context.

## Events

| `ev.kind` | Fields |
|-----------|--------|
| `GLINT_EV_CLOSE` | `glint_should_close(ctx)` is now true. |
| `GLINT_EV_RESIZE` | `w`, `h`. |
| `GLINT_EV_KEY_DOWN`, `GLINT_EV_KEY_UP` | `key` (`GLINT_KEY_*`), `mods` (`GLINT_MOD_SHIFT`, `_CTRL`, `_ALT`). |
| `GLINT_EV_MOUSE_MOVE` | `x`, `y` from the top-left. |
| `GLINT_EV_MOUSE_DOWN`, `GLINT_EV_MOUSE_UP` | `button` (`GLINT_MOUSE_LEFT`, `_MIDDLE`, `_RIGHT`), `x`, `y`. |
| `GLINT_EV_SCROLL` | `dy`: 1 up, -1 down. |
| `GLINT_EV_FOCUS` | `x`: 1 gained, 0 lost. |

| Function | What it does |
|----------|--------------|
| `glint_poll(ctx, &ev) -> bool` | Takes the next event of an own window; false when none is left. |
| `glint_key_down(ctx, key) -> bool`, `glint_mouse_down(ctx, button) -> bool` | Current key and button state. |
| `glint_should_close(ctx) -> bool`, `glint_set_should_close(ctx, bool)` | The close flag. |

`ctx->mouse_x` and `ctx->mouse_y` hold the pointer. Key codes name physical keys: letters and digits are their upper-case ASCII codes, space is 32, other printable keys are the ASCII code of their unshifted US symbol. Named keys include `GLINT_KEY_ESCAPE`, `_ENTER`, `_TAB`, `_BACKSPACE`, the arrows, `_F1` (F1 to F12 are `GLINT_KEY_F1 + 0..11`) and `GLINT_KEY_KP_0 + 0..9`.
For typed text, cursors, fullscreen, HiDPI, the clipboard, gamepads or Wayland, make the window with the [`window`](https://github.com/Lex-Dellimere/window) library and pass its handle to `glint_open_existing`.
A failed `glint_open_existing` returns 0, frees what Glint made and leaves your window as it was.

## Helpers

| Function | What it does |
|----------|--------------|
| `glint_enable_debug_output() -> bool` | Prints driver debug messages to stderr; use with `cfg.debug`. |
| `glint_read_rect(ctx, x, y, w, h, format, out: uint8*, stride: int32)` | Reads a rectangle, top row first. `format` is `GLINT_FORMAT_RGBA` or `GLINT_FORMAT_BGRA`; `stride` is the bytes between rows (0 means w * 4, else a multiple of 4). |
| `glint_read_rgba(ctx, out: uint8*)` | Reads the whole drawable as RGBA8; `out` holds width * height * 4 bytes. |
| `glint_read_pixel(ctx, x, y) -> uint32` | One pixel as 0xAARRGGBB. |
| `glint_write_ppm(path: cstring, w, h, rgba: uint8*) -> bool` | Saves RGBA pixels as a PPM image. |

## Shaders

The one shot functions return a GL name, or 0 with the log in `glint_error()`. Compile errors name the file and line, inside `#include`d files too. `#include "file"` paths are relative to the including file (to the current folder for strings) and nest 16 deep; `#version` stays in the top file.

| Function | What it does |
|----------|--------------|
| `glint_shader(kind, src: string) -> uint32` | Compiles one shader from a string. |
| `glint_shader_file(kind, path: string) -> uint32` | Compiles one shader from a file. |
| `glint_shader_spirv(kind, data: uint8*, len: int64, entry: cstring) -> uint32` | A SPIR-V shader; needs GL 4.6 or `GL_ARB_gl_spirv`. |
| `glint_shader_spirv_file(kind, path: string, entry: cstring) -> uint32` | The same from a `.spv` file. |
| `glint_link(shaders: uint32*, n, separable: bool) -> uint32` | Links compiled shaders and deletes them. |
| `glint_program(vs: string, fs: string) -> uint32` | A vertex and fragment program from strings. |
| `glint_program_files(vs_path: string, fs_path: string) -> uint32` | The same from files. |
| `glint_program_start(vs: string, fs: string) -> uint32` | Starts compiling and returns at once. |
| `glint_program_poll(prog) -> int32` | 1 ready, 0 still compiling, -1 failed (the program is deleted). Many drivers report ready at once and compile on the first draw, so draw one hidden warm-up frame first. |
| `glint_read_file(path: cstring, &len: int64) -> uint8*` | A whole file, NUL-terminated; free it with `free`. 0 if unreadable. |

A `GlintProgram` remembers its stages, rebuilds itself and caches uniform locations.

```mettle
var p: GlintProgram* = glint_program_new();
glint_program_add_file(p, GL_VERTEX_SHADER, "shaders/cube.vert");
glint_program_add_file(p, GL_FRAGMENT_SHADER, "shaders/cube.frag");
if (!glint_program_build(p)) { print_cstr(glint_error()); }
```

| Function | What it does |
|----------|--------------|
| `glint_program_new() -> GlintProgram*` | An empty program. |
| `glint_program_add_file(p, kind, path)` | A stage from a file. |
| `glint_program_add_source(p, kind, src)` | A stage from a string (copied). |
| `glint_program_add_spirv(p, kind, path, entry)` | A stage from a SPIR-V file. |
| `glint_program_build(p) -> bool` | Compiles and links all stages; on failure the old program stays. |
| `glint_program_reload(p) -> int32` | Rebuilds if a file changed: 1 rebuilt, 0 unchanged, -1 failed (old one kept). Cheap enough for every frame. |
| `glint_program_use(p)` | `glUseProgram(p->id)`. |
| `glint_program_free(p)` | Deletes the program and frees `p`. |
| `glint_loc(p, name) -> int32` | A cached uniform location; -1 if the uniform is not active. |
| `glint_set_int`, `glint_set_float`, `glint_set_vec2(p, name, x, y)`, `glint_set_vec3`, `glint_set_vec4`, `glint_set_sampler(p, name, unit)` | Uniform setters; false when the uniform is missing. |
| `glint_set_mat3(p, name, m: float32*)`, `glint_set_mat4(p, name, m: float32*)` | 9 or 16 floats, column by column. |
| `glint_uniform(prog, name: cstring) -> int32` | `glGetUniformLocation` for programs made without `GlintProgram`. |
| `glint_uniform_count(prog)`, `glint_attrib_count(prog)` | The number of active uniforms and attributes. |
| `glint_uniform_info(prog, i, name: uint8*, cap, &type: uint32, &size: int32) -> int32` | Name, GL type and array size of uniform `i`; returns its location. |
| `glint_attrib_info(prog, i, name, cap, &type, &size) -> int32` | The same for attribute `i`. |
| `glint_glsl_type(type) -> string` | `"vec3"`, `"mat4"`, `"sampler2D"`. |
| `glint_program_print(prog)` | Prints every active attribute and uniform. |
| `glint_pipeline(vs_prog, fs_prog) -> uint32` | A program pipeline from two separable programs (`p->separable = true` before building); bind with `glBindProgramPipeline`. |
| `glint_pipeline_check(pp) -> bool` | Validates the pipeline; the log is in `glint_error()`. |

`p->id` is the GL program (0 until a build works) and `p->version` rises on each successful build.

## GL functions

`glint_gl` declares each GL 4.6 core function (`GLINT_GL_FUNCTION_COUNT`, 657) as a function pointer filled when a context is made; `glint_load_gl(getproc)` refills them and returns how many were missing. `glint_ext` does the same for ARB, KHR and EXT extensions through `glint_load_ext(getproc)`, and `GLINT_EXT_NAMES` lists the extension names. Extensions that became core use their core names. Functions removed from core 3.2 are not declared.

`tools/glgen.py` generates both files from `registry/gl.xml`; `mbuild gen` runs it.

## Preview and math

`glint/glint_preview` is documented in [preview.md](preview.md).

`glint/glint_math` has `GlintVec3 { x, y, z }` and `GlintMat4 { m: float32[16] }` in GL's column order, with angles in radians: `glint_vec3`, `glint_vec3_add`, `_sub`, `_scale`, `_dot`, `_cross`, `_length`, `_normalize`, `glint_mat4_identity`, `glint_mat4_mul(a, b)` (b applies first), `glint_mat4_translate`, `glint_mat4_scale`, `glint_mat4_rotate(angle, axis)`, `glint_mat4_perspective(fovy, aspect, near, far)`, `glint_mat4_ortho`, `glint_mat4_look_at(eye, center, up)`, `glint_radians`, `glint_sin`, `glint_cos`, `glint_tan`, `glint_sqrt` and `GLINT_PI`.
