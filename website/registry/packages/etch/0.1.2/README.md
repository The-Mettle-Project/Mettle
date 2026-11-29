# Etch

Image decoding, encoding and pixel tools for [Mettle](https://github.com/The-Mettle-Project/Mettle), in pure Mettle. It reads and writes PNG, JPEG, QOI, BMP, TGA, Radiance HDR and PNM, and reads APNG and GIF.

## Add it

Etch uses [Press](https://github.com/Lex-Dellimere/Press) for PNG's DEFLATE. Clone both next to your project:

```bash
git clone https://github.com/Lex-Dellimere/Press press
git clone https://github.com/Lex-Dellimere/Etch etch
```

Then add Etch to your `mbuild.mettle` and `import "etch/etch";`:

```mettle
fn deps() {
  mb_dep_path("etch", "../etch");
}
```

## Example

```mettle
import "std/io";
import "etch/etch";

fn main() -> int32 {
  var img: EtchImage;
  var rc: int32 = etch_load("photo.jpg", &img, (EtchOpts*)0);
  if (rc != ETCH_OK) { println("load: {etch_error_text(rc)}"); return 1; }

  var small: EtchImage;
  etch_resize(&img, img.width / 4, img.height / 4, ETCH_FILTER_LANCZOS, &small);
  rc = etch_save("thumb.png", &small);

  etch_image_free(&small);
  etch_image_free(&img);
  return 0;
}
```

## Documentation

See [docs/api.md](docs/api.md) for the API reference.

## License

Apache-2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE).
