# font

Fonts and text for [Mettle](https://github.com/The-Mettle-Project/Mettle) in pure Mettle: TrueType and OpenType parsing, rasterising, SDF and MSDF, a glyph atlas, shaping, line breaking and text layout.

## Start

```bash
mbuild get font
```

```mettle
import "std/io";
import "std/mem";
import "font/font";

fn main(argc: int32, argv: cstring*) -> int32 {
  var fp: cstring = fopen(argv[1], "rb");
  var data: uint8* = (uint8*)malloc(64 << 20);
  var n: int64 = fread((cstring)data, 1, 64 << 20, fp);
  fclose(fp);

  var face: FontFace;
  if (font_init(&face, data, n, 0) != FONT_OK) { return 1; }
  var o: FontLayoutOpts;
  o.size = 18.0;
  o.max_width = 320.0;
  var text: string = "The office affluent fjord, waving AVATARs.";
  var l: FontLayout;
  font_layout(&face, text.chars, (int64)text.length, &o, &l);
  if (l.glyphs.len == 0) { println("no glyphs"); }
  font_layout_free(&l);
  return 0;
}
```

See [docs/api.md](docs/api.md) for the API and [examples/](examples) for programs that render text to an image and build an atlas.

## License

Apache-2.0. See [LICENSE](LICENSE).
