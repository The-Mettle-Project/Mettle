# raize_resource API

Exported functions by module. Import a module as `import "raize_resource/<module>";`.

## action

- `rz__validate(def: RzResourceDef*, rec: rawptr, errs: RzErrors*) -> int32` resource/action, resource/api.
- `rz__create(dl: RzDataLayer*, def: RzResourceDef*, rec: rawptr, id: int64*, errs: RzErrors*) -> int32` generated <snake>_create, resource/api.
- `rz__read(dl: RzDataLayer*, def: RzResourceDef*, out: RzRecords*, arena: RzArena*) -> int32` generated <snake>_read, resource/api.
- `rz__get(dl: RzDataLayer*, def: RzResourceDef*, id: int64, out: rawptr, arena: RzArena*) -> int32` generated <snake>_get, resource/api.
- `rz__count(dl: RzDataLayer*, def: RzResourceDef*) -> int32` generated <snake>_count.
- `rz__destroy(dl: RzDataLayer*, def: RzResourceDef*, id: int64, errs: RzErrors*) -> int32` generated <snake>_destroy, resource/api.
- `rz__action(dl: RzDataLayer*, def: RzResourceDef*, name: string, id: int64, errs: RzErrors*, out: rawptr, arena: RzArena*) -> int32` generated <snake>_<action>, resource/api.
- `rz__update(dl: RzDataLayer*, def: RzResourceDef*, id: int64, src: rawptr, mask: int64, errs: RzErrors*, out: rawptr, arena: RzArena*) -> int32` generated <snake>_update, resource/api.

## api

- `rz__record_json(b: RzBuf*, def: RzResourceDef*, rec: rawptr)` resource/api, generated code.
- `rz__api_error_json(b: RzBuf*, rc: int32, errs: RzErrors*) -> int32` resource/api, tests/unit/resource_test.
- `rz__api_list(ctx: RzContext*, dl: RzDataLayer*) -> int32` generated <Type>__api_list.
- `rz__api_get(ctx: RzContext*, dl: RzDataLayer*) -> int32` generated <Type>__api_get.
- `rz__api_create(ctx: RzContext*, dl: RzDataLayer*) -> int32` generated <Type>__api_create.
- `rz__api_update(ctx: RzContext*, dl: RzDataLayer*) -> int32` generated <Type>__api_update.
- `rz__api_destroy(ctx: RzContext*, dl: RzDataLayer*) -> int32` generated <Type>__api_destroy.
- `rz__api_action(ctx: RzContext*, dl: RzDataLayer*, name: string) -> int32` generated <Type>__api_<action>.

## def

- `rz__resource_ready(def: RzResourceDef*) -> bool` generated <snake>_resource().
- `rz__resource_begin(def: RzResourceDef*, name: string, type_name: string, size: int64)` generated <snake>_resource().
- `rz__resource_field(def: RzResourceDef*, name: string, kind: Kind, offset: int64, size: int64)` generated <Type>__init_fields (its comptime for).
- `rz__attr_required(def: RzResourceDef*, i: int32)` generated <snake>_resource().
- `rz__attr_max_length(def: RzResourceDef*, i: int32, n: int32)` generated <snake>_resource().
- `rz__attr_min_length(def: RzResourceDef*, i: int32, n: int32)` generated <snake>_resource().
- `rz__action_create(def: RzResourceDef*, accept: int64)` generated <snake>_resource().
- `rz__action_update(def: RzResourceDef*, accept: int64)` generated <snake>_resource().
- `rz__action_read(def: RzResourceDef*)` generated <snake>_resource().
- `rz__action_destroy(def: RzResourceDef*)` generated <snake>_resource().
- `rz__action_custom(def: RzResourceDef*, name: string, change: fn(rawptr) -> void)` generated <snake>_resource().
- `rz__resource_end(def: RzResourceDef*)` generated <snake>_resource().
- `rz__resource_action(def: RzResourceDef*, kind: int32, name: string) -> int32` resource/action, resource/api.

## errors

- `rz_errors_clear(e: RzErrors*)` Resets `e` to "no errors" (RZ_OK, count 0).
- `rz_errors_count(e: RzErrors*) -> int32` Number of field errors recorded in `e`.
- `rz_error_text(e: RzErrors*, field: string) -> string` The message recorded for `field`, or "" when that field is fine.
- `rz__errors_add(e: RzErrors*, field: string, text: string)` resource/action.
- `rz__errors_code(e: RzErrors*, code: int32) -> int32` resource/action.

## layer

- `rz_data_layer_free(dl: RzDataLayer*)` Closes a data layer and frees it, with every record it kept.
- `rz_field_get_str(rec: rawptr, f: RzField*) -> string` Reads a string field.
- `rz_field_set_str(rec: rawptr, f: RzField*, s: string)` Writes a string field (the view itself; nothing is copied or freed).
- `rz_field_get_int(rec: rawptr, f: RzField*) -> int64` Reads an int32 or int64 field, widened to int64.
- `rz_field_set_int(rec: rawptr, f: RzField*, v: int64)` Writes an int32 or int64 field (int32 truncates).
- `rz_field_get_bool(rec: rawptr, f: RzField*) -> bool` Reads a bool field.
- `rz_field_set_bool(rec: rawptr, f: RzField*, v: bool)` Writes a bool field.
- `rz_record_copy_into(def: RzResourceDef*, dst: rawptr, src: rawptr, arena: RzArena*) -> int32` Copies record `src` into `dst`, with every string copied into `arena`, so `dst` stays valid after the source changes or is freed.
- `rz__record_own(def: RzResourceDef*, dst: rawptr, src: rawptr) -> int32` resource/mem.
- `rz__record_free_strings(def: RzResourceDef*, rec: rawptr)` resource/mem.
