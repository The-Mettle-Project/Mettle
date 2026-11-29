# csv

A CSV reader and writer for Mettle. It handles RFC 4180 and the common dialects (any delimiter, quote and escape bytes, comments, headers), reads records into structs by header name, and reports errors with line and column.

## Use

```bash
mbuild get csv
```

```mettle
import "std/io";
import "csv/csv";

fn main() -> int32 {
  var r: CsvReader* = csv_reader_open("prices.csv", csv_dialect());
  if (r == 0) { return 1; }
  var rec: CsvRecord;
  while (true) {
    var st: int32 = csv_read(r, &rec);
    if (st == CSV_END) { break; }
    if (st == CSV_ERROR) {
      var buf: uint8[200];
      println(csv_error_format(csv_reader_error(r), &buf[0], 200));
      break;
    }
    println("{csv_record_get(&rec, 0)} costs {csv_record_get(&rec, 1)}");
  }
  csv_reader_free(r);
  return 0;
}
```

The [API reference](docs/api.md) lists every function.

## License

Apache-2.0. See [LICENSE](LICENSE). Test data from other projects is listed in [THIRD_PARTY.md](THIRD_PARTY.md).
