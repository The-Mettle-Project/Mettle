# Live preview

`glint_preview` is an output window that reloads shaders and files when you save them. A shader that fails to compile keeps the last good one running and shows the error at the top of the window.

```mettle
import "glint/glint_preview";

fn draw_frame(pv: GlintPreview*, user: rawptr) -> bool {
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  var view: GlintMat4 = glint_preview_view(pv);          // the orbit camera
  glint_set_mat4(prog, "view", &view.m[0]);
  ...
  return true;                                            // false: this frame went wrong
}

fn main() -> int32 {
  var pv: GlintPreview* = glint_preview_open("my scene", 0, 0, GLINT_DOCK_RIGHT);
  prog = glint_program_new();
  glint_program_add_file(prog, GL_VERTEX_SHADER, "shaders/scene.vert");
  glint_program_add_file(prog, GL_FRAGMENT_SHADER, "shaders/scene.frag");
  glint_program_build(prog);                    // a failure shows in the window
  glint_preview_program(pv, prog);              // rebuild when the files change
  glint_preview_watch(pv, "mesh.obj", &load_mesh, (rawptr)0);
  glint_preview_orbit(pv, glint_vec3(0.0, 0.0, 0.0), 3.0);
  glint_preview_run(pv, &draw_frame, (rawptr)0);
  glint_preview_close(pv);
  return 0;
}
```

`examples/preview` is a full example: run `mbuild run preview`.

## Opening

| Function | What it does |
|----------|--------------|
| `glint_preview_open(title, w, h, dock) -> GlintPreview*` | A window with a GL context. `dock` is `GLINT_DOCK_RIGHT`, `_LEFT`, `_TOP`, `_BOTTOM` or `_NONE`; a 0 size picks two fifths of the screen. `MBUILD_PREVIEW=right|left|top|bottom|off` overrides `dock`. |
| `glint_preview_headless(w, h) -> GlintPreview*` | No window; read the result with `glint_read_rgba(pv->ctx, out)`. |
| `glint_preview_wrap(ctx) -> GlintPreview*` | Uses a context you already have. |
| `glint_preview_close(pv)` | Closes the preview and its window; programs you registered stay yours to free. |

## The frame

| Function | What it does |
|----------|--------------|
| `glint_preview_run(pv, frame_cb, user) -> int32` | Runs until the window closes or Escape is pressed; `frame_cb(pv, user) -> bool` returns false when the frame went wrong. |
| `glint_preview_begin(pv) -> bool` | Starts a frame in your own loop: handles events, reloads changed files and binds the framebuffer. False once the window is closed. |
| `glint_preview_end(pv, ok: bool)` | Ends the frame. With `ok` false the last good frame is shown instead, with a notice. |
| `glint_preview_target(pv) -> uint32` | The framebuffer frames draw into; bind it again after drawing to others. |

`pv->time` is the seconds since the preview opened, `pv->frame` counts frames, and `pv->events[0 .. pv->nevents]` holds this frame's window events.

## Watching files

| Function | What it does |
|----------|--------------|
| `glint_preview_program(pv, p: GlintProgram*)` | Rebuilds `p` when any of its files changes. On failure the old program keeps drawing and the error shows until a save fixes it. |
| `glint_preview_watch(pv, path, cb, user)` | Calls `cb(user, path)` at the start of the frame after `path` changes. |
| `glint_preview_error(pv, msg)` | Shows your own error; `""` clears it. |
| `glint_preview_status(pv, msg)` | A note at the bottom for two seconds. |
| `glint_preview_has_error(pv) -> bool`, `glint_preview_error_text(pv) -> cstring` | Whether an error is showing, and its text. |

Paths are relative to the folder the program runs in: run from the project folder.

## Orbit camera

`glint_preview_orbit(pv, target, distance)` turns it on: left drag turns, scroll zooms, R resets. `glint_preview_view(pv)`, `glint_preview_projection(pv)` (45 degree field of view) and `glint_preview_eye(pv)` give the matrices and the camera position.

## With mbuild live

`mbuild live BIN` patches your code while it runs and reports through the file named by `MBUILD_LIVE_EVENTS`. The preview reads its new lines each frame:

| Line | The preview |
|------|-------------|
| `patched NAME` | shows "patched NAME" and clears a code error |
| `patch-error MSG` / `build-error MSG` | shows MSG at the top until the next `patched` or `built` |
| `built` | clears a code error |
| `paused` / `resumed` | shows or hides "paused (waiting for a fix)" |
| `changed PATH` / `removed PATH` | shows a note (file watching reloads on its own) |

Patches apply in `glint_preview_end`, between frames, so keep drawing code in functions that `frame_cb` calls, not in `main`. `glint_preview_live_events(pv, path)` reads events from a file you choose.
