# args

Command-line argument parsing for Mettle: flags, typed options, positionals, subcommands, help text and shell completions.

## Install

```bash
mbuild get args
```

## Example

```mettle
import "std/io";
import "args/args";

fn main() -> int32 {
  var a: Args;
  args_init(&a, "tool", "builds things");
  var verbose: int64 = 0;
  args_count(&a, &verbose, 'v', "verbose", "say more");
  var jobs: int64 = 0;
  args_int(&a, &jobs, 'j', "jobs", 4, "parallel jobs");
  var files: string[64];
  var nfiles: int32 = 0;
  args_rest(&a, &files[0], 64, &nfiles, "FILE", "files to build");

  var code: int32 = args_run(&a);
  if (code >= 0) { return code; }
  println("jobs={jobs} verbose={verbose} files={nfiles}");
  return 0;
}
```

A fuller program with subcommands is in [examples/demo](examples/demo/main.mettle).

## Docs

[API reference](docs/api.md)

## License

Apache-2.0. See [LICENSE](LICENSE).
