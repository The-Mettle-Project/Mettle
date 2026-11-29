# Adding a platform

`src/sysinfo.mettle` picks a backend with guarded imports:

```mettle
import "sysinfo/os/linux/backend.mettle" if linux;
import "sysinfo/os/none.mettle" if windows;
import "sysinfo/os/none.mettle" if macos;
```

A backend exports four functions and keeps its state behind `Sysinfo.os`:

```mettle
fn sysinfo_os_open(s: Sysinfo*, what: uint32, root: string) -> int32
fn sysinfo_os_refresh(s: Sysinfo*, what: uint32) -> int32
fn sysinfo_os_close(s: Sysinfo*)
fn sysinfo_os_signal(pid: int64, sig: int32) -> int32
```

To add one, create `src/sysinfo/os/<platform>/backend.mettle`, point the guarded import at it, and fill the sections the platform can give. Unfilled fields keep their missing values. Set a section's `status` to `SYSINFO_E_UNSUPPORTED` when the platform has nothing for it.

The fixture tests under `tests/` run against a fake Linux tree. A new backend brings its own tests and reuses `tests/live_test.mettle`.
