# canvas

2D vector drawing for Mettle, on the CPU, in pure Mettle.

It draws paths, strokes, gradients, images and text into RGBA or BGRA pixmaps with exact-area anti-aliasing and saves them as PNG.

```mettle
import "canvas/image";

fn main() -> int32 {
  var pm: CanvasPixmap;
  canvas_pixmap_new(&pm, 200, 200);
  var ctx: CanvasContext;
  canvas_init(&ctx, &pm);
  var path: CanvasPath;
  canvas_svg_path("M20 20 L180 60 Q 120 180 20 140 Z", &path);
  var paint: CanvasPaint = canvas_paint_hex(0xd03030ff);
  canvas_fill_path(&ctx, &path, &paint, CANVAS_NONZERO);
  canvas_pixmap_save(&pm, "out.png");
  canvas_path_free(&path);
  canvas_free(&ctx);
  canvas_pixmap_free(&pm);
  return 0;
}
```

## Install

Add it with mbuild:

```mettle
mb_dep_path("canvas", "../canvas");
```

Import `canvas/canvas` for drawing, `canvas/text` to add text (needs font) or `canvas/image` to add image files (needs Etch). The API reference is in [docs/api.md](docs/api.md).

## License

Apache-2.0. See [LICENSE](LICENSE).
