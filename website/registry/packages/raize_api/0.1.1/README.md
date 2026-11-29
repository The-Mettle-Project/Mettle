# RaizeAPI

JSON APIs on raize: typed requests, problem details (RFC 9457), an OpenAPI 3.1 document, pagination, CORS, rate limits and idempotency keys.

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_api", "../raize_web/libs/api");
}
```

```mettle
import "raize_api/raize_api";
import "raize_api/types/model";

@rapi_model struct NewTask { title: string; prio: int32; }
@rapi_model struct Task { id: int64; title: string; prio: int32; }

fn create_task(r: RapiReq*) -> int32 {
  var in: NewTask* = (NewTask*)rapi_body_of(r);
  var t: Task;
  t.id = 7;
  t.title = in->title;
  t.prio = in->prio;
  return rapi_created(r, "/api/v1/tasks/7", Task_rapi(), (rawptr)&t);
}

fn tasks_app(app: RzApp*) {
  var api: RapiApi* = rapi_new(app, "/api", "Tasks", "1.0.0");
  rapi_len(rapi_field_type(NewTask_rapi(), "title"), 1, 120);
  rapi_range(rapi_field_type(NewTask_rapi(), "prio"), 1, 5);
  rapi_read_only(Task_rapi(), "id");

  rapi_group(api, "/v1");
  var op: RapiOp* = rapi_post(api, "/tasks", &create_task);
  rapi_body(op, NewTask_rapi());
  rapi_returns(op, 201, Task_rapi(), "The new task");
  rapi_group_end(api);
}

fn main() -> int32 { return rz_run("tasks", &tasks_app); }
```

The API reference is [docs/api.md](docs/api.md); [docs/guide.md](docs/guide.md) walks through each part and [docs/standards.md](docs/standards.md) lists the standards followed.

## License

Apache License 2.0. See [LICENSE](LICENSE).
