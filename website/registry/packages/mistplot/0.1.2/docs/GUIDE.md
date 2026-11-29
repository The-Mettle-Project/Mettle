# MistPlot guide

## Ownership

1. A chart copies everything you give it. `mp_chart_free` releases all of it.
2. An `MpBuf` you pass in belongs to you; each call clears it and fills it.
3. Pointers returned from a chart (`mp_chart_scene`, `mp_chart_svg_view`) are borrowed: valid while you hold `mp_chart_lock`, until the next render.
4. An integration registration borrows the chart. Unregister it before you free the chart.
5. Returned strings are views of a buffer you passed, or static text.

Every call returns `MP_OK` or an `MP_ERR_*` code; the chart also keeps the first error (`mp_chart_error`). Size, scale and text measurement are passed per render. Call `mp_chart_share(c)` before other threads touch a chart.

The integrations live outside `src/`, so an app imports one by path, for example `import "../mistplot/integrations/raize/mp_raize";`, and maps its host library itself.

## RaizeWeb

`integrations/raize/mp_raize.mettle`. Map `raize_core`, `raize_realtime`, `raize_app` and `raize_template`. Every helper returns the HTTP status it built.

```mettle
import "raize_core/context/context";
import "raize_app/app";
import "mistplot/mistplot";
import "../mistplot/integrations/raize/mp_raize";

var g_sales: MpChart* = 0;            // keep module-scope charts behind a pointer

fn h_sales(ctx: RzContext*) -> int32 { return mp_raize_svg(ctx, g_sales, 640.0, 360.0); }

fn sales_app(app: RzApp*) {
  g_sales = mp_chart_new(MP_BAR);
  var s: int32 = mp_chart_series(g_sales, "requests");
  mp_chart_set_value(g_sales, s, "north", 420.0);
  if (mp_chart_error(g_sales) == MP_OK) { rz_get(app, "/sales.svg", &h_sales); }
}
```

`mp_raize_svg` sends an `ETag` of `<generation>-<seq>`, so an unchanged chart costs a 304. `mp_raize_channel(app, c, topic, socket_path)` registers a live chart on a channel and shares it; call `mp_raize_notify(c)` after a batch of pushes. See `integrations/raize/examples/dashboard.mettle`.

## MythicUI

`integrations/mythic/mp_mythic.mettle`. Map MythicUI as `mythic`.

```mettle
fn frame(ui: MythicUi*, ud: rawptr) {
  var app: App* = (App*)ud;
  if (ui->pass == 0) {                  // MythicUI may run a frame 3 times
    var t: float64 = (float64)mythic_time_us(ui) / 1000000.0;
    mp_chart_push(app->cpu, 0, t, read_cpu());
    mp_chart_set_now(app->cpu, t);
  }
  mp_mythic_chart(ui, app->cpu, mythic_grow(), mythic_fixed(320));
}
```

Push on pass 0 only and call `mp_mythic_chart` on every pass. It follows the MythicUI theme unless you called `mp_chart_set_theme`, and asks for the next frame while the chart is live. `mp_chart_set_now(c, t)` takes your clock in x units each frame: the window becomes `[t - span, t]` and scrolls continuously, and an automatic y axis eases towards the data; `mp_chart_clear_now` and `mp_chart_set_y_ease(c, false)` turn this off. `mp_mythic_save_png(c, w, h, scale, path)` writes a HiDPI PNG. A frame costs O(plot width) however many samples a sorted series holds. See `integrations/mythic/examples/live_dashboard.mettle`.

## MeoDB

`integrations/meodb/mp_meo.mettle`, on MeoDB's committed-change feed. Map MeoDB as `meodb`. A chart follows a table: reload it on a change with `mp_meo_watch_table`, or map columns with `mp_meo_watch_xy` and committed inserts go straight in. Call `mp_meo_poll(watch)` on a poll thread to apply changes. Only committed changes count: a rolled-back transaction reloads nothing, and a reader that fell behind the feed reloads everything. `mp_meo_table_stats` gives when a table last changed. When the writer is another process, `mp_meo_probe_check` watches the file's commit counter. See `integrations/meodb/examples/meo_live_chart.mettle`.

## Terminal and files

Modes are `MP_TERM_BRAILLE`, `MP_TERM_BLOCKS` and `MP_TERM_ASCII` (`MP_TERM_AUTO` picks blocks for bar charts); add `MP_TERM_PLAIN` for no escape codes. `mp_chart_svg(c, w, h, out)` fills a buffer and `mp_chart_save_svg(c, w, h, path)` saves it.

## Compiler issues

- `--release`: assigning a struct returned by value to a module-scope variable fails (`global_access`) when it nests a struct from another module. Keep such globals on the heap and fill `MpChartInfo` through an out-pointer.
- Debug: an exported function with a `string` parameter, called through a function pointer, receives a garbage string, so callbacks are never exported (`tools/lint.sh` checks it).
- A literal `0` cannot be passed for a function-pointer parameter.
