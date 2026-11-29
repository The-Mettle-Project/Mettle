# RaizeTemplate

String templates for the raize web framework: HTML and text rendering with escaping and sections.

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_template", "../raize_web/libs/template");
}
```

```mettle
import "std/io";
import "raize_core/core";
import "raize_template/template";

fn main() -> int32 {
  var decls: RzVarMap;
  rz_vars_init(&decls);
  rz_vars_set(&decls, "name", "");
  var t: RzTemplate* = rz_template_new();
  if (rz_template_compile(t, "Hello {{{{name}}!", &decls) != RZ_TPL_OK) { return 1; }
  var vars: RzVarMap;
  rz_vars_init(&vars);
  rz_vars_set(&vars, "name", "world");
  var s: string = rz_template_render(t, &vars);
  println(s);
  rz_str_free(s);
  rz_template_free(t);
  return 0;
}
```

The API reference is [docs/api.md](docs/api.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).
