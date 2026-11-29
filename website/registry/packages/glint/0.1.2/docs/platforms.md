# Platforms

## Linux

Glint loads `libEGL.so.1`, `libX11.so.6` and, for GLX, `libGLX.so.0` (or `libGL.so.1`) with `dlopen` when the first context is made, so a program that imports Glint links against libc and a machine without GL gets an error from `glint_open_*`. It tries EGL first and falls back to GLX; `cfg.backend` forces one.

An own window opens the display named by `DISPLAY`. For an existing window, make it with the visual from `glint_x11_visual` and a colormap for that visual, because GL can draw only into a window whose visual matches the config. Glint opens its own connection to the X server and leaves yours alone.

A headless context uses EGL and needs no X server. Glint tries an EGL device (a real GPU), then Mesa's surfaceless platform, then the default display. `GLINT_EGL_PLATFORM=surfaceless` skips the device step. `__EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json` picks Mesa under glvnd and `LIBGL_ALWAYS_SOFTWARE=1` picks its software renderer.

With libX11 1.7 or newer, a broken X connection makes Glint calls return and `glint_context_lost` true, because Glint replaces Xlib's process-wide IO error handler. A display your program opens itself still exits unless you call `XSetIOErrorExitHandler` on it.

Wayland (use XWayland or the `window` library) and GLX headless are not supported.

## Windows

Glint loads `opengl32.dll` with `LoadLibraryA`; the program links `user32` and `gdi32`. WGL needs a context before it gives out `wglChoosePixelFormatARB`, so the first context also makes and drops a hidden window.

An existing window's class should have `CS_OWNDC`. If the window has no pixel format, Glint sets one; Windows allows that once per window, so it stays set even when making the context fails. A headless context uses a hidden window.

`mbuild wintest` runs the tests as Windows programs under wine on a private Xvfb (`:96`); it needs a Windows build of the compiler in `MBUILD_METTLE_WINDOWS`.

## Shared contexts and damage

`glint_swap_damage` maps to `eglSwapBuffersWithDamageKHR` or `EXT`; GLX and WGL swap the whole frame. `glint_open_shared` shares textures, buffers, shaders and programs but not framebuffers or vertex arrays, so its colour buffer is a texture.

Glint asks for `want_major.want_minor` (4.6) and steps down to `major.minor` (3.3), always with a core profile.
