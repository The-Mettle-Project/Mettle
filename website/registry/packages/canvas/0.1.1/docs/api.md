# canvas API

Import `canvas/canvas` for drawing, `canvas/text` to add text (needs font), or `canvas/image` to add image files (needs Etch). Names start with `canvas_`, `Canvas` or `CANVAS_`. Functions that can fail return `CANVAS_OK` (0) or a negative code (`CANVAS_E_ARG`, `_MEM`, `_PARSE`, `_IO`, `_LIMIT`, `_FONT`); `canvas_error_text(rc)` gives a message.

## Pixmaps

`CanvasPixmap` holds premultiplied 8-bit pixels, rows top to bottom, in `CANVAS_RGBA` or `CANVAS_BGRA` order.

| Function | Does |
|---|---|
| `canvas_pixmap_new(pm, w, h)` | transparent pixels, up to 32767 a side |
| `canvas_pixmap_wrap(pm, data, w, h, stride, order)` | draw into memory you own (stride 0 means `w * 4`) |
| `canvas_pixmap_free(pm)` | frees owned pixels |
| `canvas_pixmap_get(pm, x, y)`, `canvas_pixmap_set` | one premultiplied pixel as `uint32`, red in the low byte |
| `canvas_pixmap_color(pm, x, y)` | one pixel as a straight `CanvasColor` |
| `canvas_pixmap_fill(pm, c)` | sets every pixel |
| `canvas_pixmap_copy(src, dst)` | an owned copy |
| `canvas_pixmap_row(pm, y)` | the address of a row |
| `canvas_pixmap_save(pm, path)` | writes a file, format from the extension (`canvas/image`) |
| `canvas_pixmap_load(pm, path)` | reads an image file (`canvas/image`) |
| `canvas_pixmap_encode_png(pm, &buf)` | PNG bytes in an `EtchBuf` (`canvas/image`) |
| `canvas_pixmap_to_image`, `canvas_pixmap_from_image` | convert to and from `EtchImage` (`canvas/image`) |

## Colors

| Function | Does |
|---|---|
| `canvas_rgba(r, g, b, a)` | straight `CanvasColor`, each 0 to 1 |
| `canvas_rgba8(r, g, b, a)` | the same from bytes 0 to 255 |
| `canvas_hex(0xRRGGBBAA)` | the same from hex |

## Paths

| Function | Does |
|---|---|
| `canvas_move_to`, `canvas_line_to`, `canvas_quad_to`, `canvas_cubic_to`, `canvas_close` | segments |
| `canvas_svg_arc_to(p, rx, ry, rotation_deg, large, sweep, x, y)` | the SVG `A` command |
| `canvas_arc(p, cx, cy, r, a0, a1, ccw)` | HTML canvas `arc()`, radians |
| `canvas_ellipse_arc(p, cx, cy, rx, ry, rotation, a0, a1, ccw)` | HTML canvas `ellipse()` |
| `canvas_arc_to(p, x1, y1, x2, y2, r)` | HTML canvas `arcTo()` |
| `canvas_rect`, `canvas_round_rect(p, x, y, w, h, rx, ry)`, `canvas_oval`, `canvas_circle` | closed shapes |
| `canvas_path_bounds(p, &rect)` | bounds of all points; false when empty |
| `canvas_path_transform(p, m)`, `canvas_path_append(dst, src)` | edit a path |
| `canvas_path_reset(p)`, `canvas_path_free(p)` | empty it keeping memory, or free it |
| `canvas_svg_path(text, p)`, `canvas_svg_path_bytes(ptr, n, p)` | parse SVG path data; on an error the path keeps what came before and the result is `CANVAS_E_PARSE` |

## Drawing

| Function | Does |
|---|---|
| `canvas_init(&ctx, &pm)`, `canvas_free(&ctx)` | start and end drawing on a pixmap (the pixmap is not freed) |
| `canvas_save(ctx)`, `canvas_restore(ctx)` | push and pop transform and clip |
| `canvas_fill_path(ctx, path, &paint, rule)` | fills with `CANVAS_NONZERO` or `CANVAS_EVENODD` |
| `canvas_stroke_path(ctx, path, &stroke, &paint)` | strokes |
| `canvas_fill_rect`, `canvas_stroke_rect` | rectangles |
| `canvas_draw_pixmap(ctx, src, x, y, &paint)` | draws an image at (x, y) in user space |
| `canvas_clear(ctx, color)` | sets every pixel, ignoring transform and clip |
| `canvas_set_tolerance(ctx, px)` | curve flattening tolerance in device pixels, default 0.1 |
| `canvas_clip_path(ctx, path, rule)`, `canvas_clip_rect(ctx, x, y, w, h)` | narrow the clip, anti-aliased |
| `canvas_reset_clip(ctx)` | removes the clip of the current level |
| `canvas_stroke_to_path(path, &st, tol, &out)` | the stroke outline as a path to fill non-zero |

## Transforms

`CanvasTransform { a, b, c, d, e, f }` is SVG's `matrix(a b c d e f)`.

| Function | Does |
|---|---|
| `canvas_matrix`, `canvas_identity`, `canvas_translation`, `canvas_scaling` | make a transform |
| `canvas_rotation`, `canvas_skewing` | angles in radians, rotation clockwise on screen |
| `canvas_t_mul(m, n)` | n applies first |
| `canvas_t_invert(m, &out)` | false when not invertible |
| `canvas_t_point` | maps a point |
| `canvas_set_transform`, `canvas_get_transform`, `canvas_transform(ctx, m)` | the context transform; `canvas_transform` multiplies, m first |
| `canvas_translate`, `canvas_scale`, `canvas_rotate` | change the context transform |

## Strokes

`canvas_stroke(width)` gives a `CanvasStroke` with miter joins, butt caps and miter limit 4.

| Field | Meaning |
|---|---|
| `width` | user units; 0 draws a hairline one device pixel wide |
| `join` | `CANVAS_JOIN_MITER`, `_ROUND`, `_BEVEL` |
| `cap` | `CANVAS_CAP_BUTT`, `_ROUND`, `_SQUARE` |
| `miter_limit` | past this ratio a miter becomes a bevel |
| `dashes`, `ndashes`, `dash_offset` | SVG `stroke-dasharray` and `stroke-dashoffset` |

A stroke of more than `CANVAS_MAX_OUTLINE` points or a million dashes fails with `CANVAS_E_LIMIT`.

## Paint

`CanvasPaint { color, gradient, pattern, blend, opacity, anti_alias }`: the gradient if set, else the pattern, else the color.

| Function | Does |
|---|---|
| `canvas_paint(color)`, `canvas_paint_hex(0xRRGGBBAA)` | solid paint |
| `canvas_paint_gradient(&g)`, `canvas_paint_pattern(&p)` | gradient or pattern paint |
| `canvas_linear_gradient(&g, x0, y0, x1, y1)` | linear gradient |
| `canvas_radial_gradient(&g, x0, y0, r0, x1, y1, r1)` | two-point conical gradient |
| `canvas_sweep_gradient(&g, cx, cy, start_angle)` | sweep gradient |
| `canvas_gradient_add_stop(&g, offset, color)` | adds a stop |
| `canvas_gradient_spread(&g, mode)` | `CANVAS_PAD` (default), `_REPEAT`, `_REFLECT` |
| `canvas_gradient_transform(&g, m)` | gradient space to user space |
| `canvas_gradient_free(&g)` | frees the gradient |
| `canvas_pattern(&pt, &pm)` | pattern of a borrowed pixmap, repeating, bilinear; set `spread_x`, `spread_y` (also `CANVAS_DECAL`), `filter` (`CANVAS_NEAREST`, `CANVAS_BILINEAR`) and `m` after |
| `canvas_blend_by_name(name)`, `canvas_blend_name(mode)` | convert between `paint.blend` modes and CSS names |

`paint.blend` takes `CANVAS_SRC_OVER` (default), `CANVAS_CLEAR`, `CANVAS_SRC`, `CANVAS_DST`, `CANVAS_DST_OVER`, `CANVAS_SRC_IN`, `CANVAS_DST_IN`, `CANVAS_SRC_OUT`, `CANVAS_DST_OUT`, `CANVAS_SRC_ATOP`, `CANVAS_DST_ATOP`, `CANVAS_XOR`, `CANVAS_PLUS`, `CANVAS_MULTIPLY`, `CANVAS_SCREEN`, `CANVAS_OVERLAY`, `CANVAS_DARKEN`, `CANVAS_LIGHTEN`, `CANVAS_COLOR_DODGE`, `CANVAS_COLOR_BURN`, `CANVAS_HARD_LIGHT`, `CANVAS_SOFT_LIGHT`, `CANVAS_DIFFERENCE`, `CANVAS_EXCLUSION`, `CANVAS_HUE`, `CANVAS_SATURATION`, `CANVAS_COLOR` and `CANVAS_LUMINOSITY`.

## Text (`canvas/text`)

| Function | Does |
|---|---|
| `canvas_fill_text(ctx, &face, text, x, y, size, &paint)` | fills UTF-8 text; (x, y) is the baseline start, size is pixels per em |
| `canvas_stroke_text(ctx, &face, text, x, y, size, &stroke, &paint)` | outlines text |
| `canvas_measure_text(&face, text, size)` | advance width |
| `canvas_text_path(&face, text, x, y, size, &path)` | appends glyph outlines to a path and returns the advance |

`face` is a font `FontFace`.

## Lower layers

`canvas_flatten`, `canvas_stroke_poly`, `canvas_dash_poly` and the rasteriser (`CanvasRaster`, `canvas_raster_edges`, `canvas_raster_fill`) are public.
