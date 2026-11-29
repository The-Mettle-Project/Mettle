# flux_orm

An ORM for the [MeoDB](../meodb) database, written in Mettle: models from compile-time reflection, queries, changesets with validations, relations, migrations, sessions with transactions, and Multi.

## Install

flux_orm needs the dev Mettle compiler. In your app's `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("flux_orm", "../flux_orm");
}
```

## Example

```mettle
import "std/io";
import "std/mem";
import "flux_orm/flux_orm";
import "flux_orm/adapter/meodb";

export struct Note {
  id: int64;
  text: string;
}

const NOTE_COLS: RcColumn[2] = [
  { index: 0, column: "id", ty: RC_T_I64, flags: RC_F_PK | RC_F_AUTO | RC_F_NOT_NULL },
  { index: 1, column: "text", ty: RC_T_TEXT, flags: RC_F_NOT_NULL },
];

var NOTE: RcSchema;

fn note_fields(s: RcSchema*) {
  comptime for f in typeof(Note).fields {
    rc_schema_field(s, f.name, f.type.kind, (int64)f.offset, (int64)f.type.size);
  }
}

fn note_meta() -> RcMeta {
  return rc_schema_meta(&NOTE, &note_fields, "notes", "Note", (int64)sizeof(Note),
                        &NOTE_COLS[0], 2);
}

fn main() -> int32 {
  var adapter: RcAdapter* = rc_meodb_adapter("");
  if (rc_adapter_open(adapter, "127.0.0.1:5490") != RC_OK) { return 1; }
  var s: RcSession = rc_session_new(adapter);

  var n: Note;
  memset((rawptr)&n, 0, (int64)sizeof(Note));
  var e: RcEntity = rc_entity_new(note_meta(), (rawptr)&n);
  var cs: RcChangeset = rc_changeset_new(note_meta());
  rc_changeset_cast(&cs, "text", "draft");
  rc_validate_required(&cs, "text");
  rc_repo_insert(&s, &cs, &e);
  rc_changeset_free(&cs);

  var q: RcQuery = rc_query_select(note_meta());
  rc_query_order_by(&q, "id", RC_ASC);
  var rows: RcRows;
  if (rc_repo_all(&s, &q, &rows) == RC_OK) {
    var i: int32 = 0;
    while (i < rows.n) {
      var row: Note;
      var re: RcEntity;
      rc_rows_get(&rows, i, (rawptr)&row, &re);
      println("{row.id} {row.text}");
      i = i + 1;
    }
  }
  rc_query_free(&q);
  rc_session_clear(&s);
  rc_session_free(&s);
  return 0;
}
```

## Documentation

- [API reference](API.md)
- [raize_auth storage backend](ext/raize_auth/README.md)

## License

Apache License 2.0. See [LICENSE](LICENSE).
