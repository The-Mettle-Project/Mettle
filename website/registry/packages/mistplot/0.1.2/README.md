# MistPlot

MistPlot draws line, area, bar and scatter charts for [Mettle](https://github.com/suidvandiewereld/Mettle), static or live, as SVG, an HTML figure, terminal text or MythicUI paint calls. The same chart renders the same bytes.

Add it to an app's `mbuild.mettle` and `import "mistplot/mistplot";`:

```mettle
mb_dep_path("mistplot", "../mistplot");
```

```mettle
import "std/io";
import "mistplot/mistplot";

fn main() -> int32 {
  var c: MpChart* = mp_chart_new(MP_BAR);
  mp_chart_set_title(c, "Requests by region");
  var s: int32 = mp_chart_series(c, "requests");
  mp_chart_set_value(c, s, "north", 420.0);
  mp_chart_set_value(c, s, "south", 310.0);
  var out: MpBuf* = mp_buf_new(65536);
  if (mp_chart_term(c, 60, 16, MP_TERM_BLOCKS, out) == MP_OK) { print(mp_buf_str(out)); }
  mp_buf_free(out);
  mp_chart_free(c);
  return 0;
}
```

The API reference is [docs/API.md](docs/API.md). [docs/GUIDE.md](docs/GUIDE.md) covers ownership and the RaizeWeb, MythicUI and MeoDB integrations. `./check.sh` runs the whole test gate and needs the head Mettle compiler at `../Mettle/bin/mettle`.

## License

Apache License 2.0, see [LICENSE](LICENSE).
