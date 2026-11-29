# API

```mettle
import "csv/csv";
```

Every exported name starts with `csv_`, `Csv` or `CSV_`. Fields are byte strings and the library
never changes their encoding.

## Dialects

```mettle
struct CsvDialect {
  delimiter: uint8;            // ',' by default
  quote: uint8;                // '"' by default; 0 turns quoting off
  escape: uint8;               // 0 for none, often '\\'
  double_quote: bool;          // "" inside quotes is one quote (true)
  comment: uint8;              // records starting with this byte are skipped; 0 for none
  terminator: uint8;           // CSV_TERM_ANY (CR, LF or CRLF) or one byte
  skip_initial_space: bool;    // drop spaces after a delimiter (false)
  trim: int32;                 // CSV_TRIM_NONE, _HEADERS, _FIELDS or _ALL
  strict: bool;                // report bad quoting instead of repairing it (false)
  flexible: bool;              // allow records of different lengths (false)
  has_header: bool;            // first record is a header (true)
  blank_lines: int32;          // CSV_BLANK_SKIP or CSV_BLANK_EMPTY
  keep_bom: bool;              // keep a leading UTF-8 BOM (false)
  check_utf8: bool;            // report fields that are not UTF-8 (false)
  max_record: int64;           // largest record in bytes, 0 for no limit
  quote_style: int32;          // writer: CSV_QUOTE_MINIMAL, _ALL, _NON_NUMERIC or _NEVER
  line_end: int32;             // writer: CSV_EOL_CRLF, _LF or _CR
}
```

- `csv_dialect() -> CsvDialect`: the defaults above.
- `csv_dialect_rfc4180() -> CsvDialect`: the defaults with strict quoting and ragged rows as errors.
- `csv_dialect_python() -> CsvDialect`: reads like Python's `csv.reader`.
- `csv_dialect_tsv() -> CsvDialect`: tab delimiter.
- `csv_dialect_unix() -> CsvDialect`: writes like Python's `csv.unix_dialect`, LF line ends and every field quoted.

## Reading

- `csv_reader_from_string(data: string, d: CsvDialect) -> CsvReader*`: reads bytes in memory without copying; `data` must outlive the reader.
- `csv_reader_open(path: string, d: CsvDialect) -> CsvReader*`: streams a file; returns 0 if it cannot be opened.
- `csv_reader_from_fd(fd: int64, d: CsvDialect) -> CsvReader*`: streams an open descriptor from offset 0.
- `csv_reader_from_fn(read: Fn(uint8*, int64) -> int64, d: CsvDialect) -> CsvReader*`: streams from `read(buf, max)`, which returns the bytes read, 0 at the end or a negative number on failure.
- `csv_reader_set_buffer(r: CsvReader*, size: int64)`: sets the starting buffer size of a stream (64 KiB by default).
- `csv_read(r: CsvReader*, rec: CsvRecord*) -> int32`: reads the next record and returns `CSV_RECORD`, `CSV_END` or `CSV_ERROR`.
- `csv_reader_headers(r: CsvReader*) -> CsvRecord*`: the header row, read on first use, or 0 if the dialect has none.
- `csv_reader_error(r: CsvReader*) -> CsvError`: the last error.
- `csv_reader_line(r: CsvReader*) -> int64`: line where the next record starts.
- `csv_reader_offset(r: CsvReader*) -> int64`: byte offset where the next record starts.
- `csv_reader_count(r: CsvReader*) -> int64`: records read so far, header included.
- `csv_reader_free(r: CsvReader*)`: frees the reader and closes a file it opened.

`csv_read` returns data records only. Field views stay valid until the next `csv_read` on the same reader.

```mettle
struct CsvRecord {
  fields: string*;
  n: int32;          // field count
  line: int64;       // line where the record starts, from 1
  byte: int64;       // byte offset where it starts
  index: int64;      // record number from 1, the header counted
  owned: uint8*;
}
```

- `csv_record_get(rec: CsvRecord*, i: int32) -> string`: field `i`, or `""` when there is none.
- `csv_record_find(rec: CsvRecord*, name: string) -> int32`: index of the first field equal to `name`, or -1.
- `csv_record_clone(rec: CsvRecord*) -> CsvRecord`: copies a record into one allocation that outlives the reader.
- `csv_record_free(rec: CsvRecord*)`: frees a clone.

## Parsing rules

These follow Python's `csv` module, and Rust's csv-core where both have the feature.

- A field is quoted only when the quote byte is its first byte, after skipped spaces.
- Inside quotes, a doubled quote is one quote, the escape byte takes the next byte as data, and delimiters and line breaks are data.
- Outside quotes, the escape byte takes the next byte as data.
- With `CSV_TERM_ANY`, CR, LF and CRLF each end a record and count as one line break.
- A comment byte counts only as the first byte of a record.
- Lenient repair, the default: a quote inside an unquoted field is data. After a closing quote the remaining bytes up to the delimiter are data and the field goes on as unquoted. A quoted field still open at the end of input ends there.
- Strict mode reports each of those cases as an error, and also an escape byte at the end of input.

## Errors

```mettle
struct CsvError {
  kind: int32;       // CSV_OK or CSV_ERR_*
  byte: int64;       // offset in the input
  line: int64;       // from 1
  column: int64;     // from 1, in bytes
  record: int64;     // from 1
  field: int32;      // from 1, 0 when the error is about the whole record
  expected: int32;   // CSV_ERR_FIELD_COUNT
  got: int32;        // CSV_ERR_FIELD_COUNT
}
```

Reading goes on after `CSV_ERR_FIELD_COUNT` and `CSV_ERR_UTF8`, which still fill `rec`, and after the typed row errors `CSV_ERR_PARSE` and `CSV_ERR_MISSING`. Every other error stops the reader.

- `CSV_ERR_QUOTE`: quote inside an unquoted field (strict).
- `CSV_ERR_AFTER_QUOTE`: data after a closing quote (strict).
- `CSV_ERR_UNCLOSED`: quoted field not closed (strict); points at the opening quote.
- `CSV_ERR_ESCAPE`: escape byte at the end of input (strict).
- `CSV_ERR_FIELD_COUNT`: record length differs from the first record, unless `flexible`.
- `CSV_ERR_UTF8`: field is not UTF-8 (`check_utf8`).
- `CSV_ERR_TOO_LARGE`: record longer than `max_record`.
- `CSV_ERR_IO`: read or write failed, or out of memory.
- `CSV_ERR_PARSE`: typed rows, a field does not hold the wanted type.
- `CSV_ERR_MISSING`: typed rows, no such column.
- `CSV_ERR_NO_HEADER`: typed rows, mapping by name needs a header row.

Functions:

- `csv_error_text(kind: int32) -> string`: short description of an error kind.
- `csv_error_format(e: CsvError, buf: uint8*, cap: int64) -> string`: writes a line such as `line 2, column 4 (record 2, field 2): quote inside an unquoted field` into `buf`, cut short if `cap` is too small.

## Writing

- `csv_writer_new(d: CsvDialect) -> CsvWriter*`: writes into memory.
- `csv_writer_create(path: string, d: CsvDialect) -> CsvWriter*`: creates or empties a file; returns 0 on failure.
- `csv_writer_to_fd(fd: int64, d: CsvDialect) -> CsvWriter*`: writes to an open descriptor from offset 0.
- `csv_writer_to_fn(write: Fn(uint8*, int64) -> int64, d: CsvDialect) -> CsvWriter*`: hands bytes to `write(buf, n)`, which returns `n` or a negative number on failure.
- `csv_write_field(w: CsvWriter*, s: string) -> bool`: one field of the current record.
- `csv_write_i64(w: CsvWriter*, v: int64) -> bool`, `csv_write_u64(w: CsvWriter*, v: uint64) -> bool`: integer fields.
- `csv_write_f64(w: CsvWriter*, v: float64) -> bool`, `csv_write_f32(w: CsvWriter*, v: float32) -> bool`: float fields in the shortest text that reads back exactly.
- `csv_write_bool(w: CsvWriter*, v: bool) -> bool`: `true` or `false`.
- `csv_write_number_text(w: CsvWriter*, s: string) -> bool`: a field that is already number text, which `CSV_QUOTE_NON_NUMERIC` leaves bare.
- `csv_write_end(w: CsvWriter*) -> bool`: ends the record.
- `csv_write_row(w: CsvWriter*, fields: string[..]) -> bool`: a whole record, as in `csv_write_row(w, "a", "b")`.
- `csv_write_record(w: CsvWriter*, rec: CsvRecord*) -> bool`: a record read by a reader.
- `csv_writer_bytes(w: CsvWriter*) -> string`: unflushed output, all of it for a memory writer; valid until the next write.
- `csv_writer_flush(w: CsvWriter*) -> bool`: sends buffered bytes to the file or function.
- `csv_writer_error(w: CsvWriter*) -> CsvError`: the last error.
- `csv_writer_close(w: CsvWriter*) -> bool`: flushes, closes a file it created and frees the writer; returns false if anything failed.
- `csv_writer_free(w: CsvWriter*)`: frees the writer without flushing.

With `CSV_QUOTE_MINIMAL` a field is quoted when it holds the delimiter, the quote, the escape byte, CR, LF or the terminator. A first field that starts with the comment byte is quoted, and so is a field that starts with a space when `skip_initial_space` is on. The only field of a record, when empty, is written `""` so it does not read back as a blank line. Quotes inside a field are doubled, or escaped when `double_quote` is off and an escape byte is set. With quoting off (`quote` is 0 or `CSV_QUOTE_NEVER`) the escape byte, if any, goes before each special byte.

## Numbers

- `csv_parse_i64(s: string, out: int64*) -> bool`, `csv_parse_u64(s: string, out: uint64*) -> bool`: decimal integers with an optional sign; false on overflow.
- `csv_parse_f64(s: string, out: float64*) -> bool`, `csv_parse_f32(s: string, out: float32*) -> bool`: correctly rounded decimal floats, and `inf`, `infinity` and `nan` in any case.
- `csv_parse_bool(s: string, out: bool*) -> bool`: `true` or `false` in any case, `1` or `0`.
- `csv_format_f64(v: float64, out: uint8*) -> int32`, `csv_format_f32(v: float32, out: uint8*) -> int32`: shortest text that reads back to `v`, in Python's `repr` layout (`1.0`, `0.0001`, `1e-05`, `1.5e+300`); `out` needs 32 bytes and the length is returned.

The parsers take the whole string with no spaces and no trailing bytes.

## Typed rows

```mettle
var s: CsvSchema* = csv_schema_new();
comptime for f in typeof(Row).fields {
  csv_schema_add(s, f.name, (int32)f.type.kind, f.offset, f.type.size);
}
```

Supported field types are `bool`, `int8` to `int64`, `uint8` to `uint64`, `float32`, `float64` and `string`. Fields of other types are skipped.

- `csv_schema_new() -> CsvSchema*`: an empty schema.
- `csv_schema_add(s: CsvSchema*, name: string, kind: int32, offset: int64, size: int64)`: adds a field.
- `csv_schema_rename(s: CsvSchema*, field: string, column: string)`: reads `field` from a column with another name.
- `csv_schema_bind(s: CsvSchema*, header: CsvRecord*) -> CsvError`: binds fields to header columns by name, or by position when `header` is 0; `CSV_ERR_MISSING` if a column is absent.
- `csv_read_row(r: CsvReader*, s: CsvSchema*, out: rawptr) -> int32`: reads and decodes the next record, binding the schema to the header on first use.
- `csv_decode(s: CsvSchema*, rec: CsvRecord*, out: rawptr) -> CsvError`: decodes one record.
- `csv_decode_free(s: CsvSchema*, row: rawptr)`: frees the strings copied into a row.
- `csv_write_header(w: CsvWriter*, s: CsvSchema*) -> bool`: writes the field names as a record.
- `csv_write_struct(w: CsvWriter*, s: CsvSchema*, row: rawptr) -> bool`: writes a struct as a record.
- `csv_schema_free(s: CsvSchema*)`: frees the schema.

Setting `s->copy_strings = true` makes decoded strings malloc'd copies; by default they are views valid until the next read. Setting `s->empty_zero = true` decodes an empty field as 0 or false instead of failing.
