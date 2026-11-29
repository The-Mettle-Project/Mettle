# sysinfo

System information for [Mettle](https://github.com/the-mettle-project/Mettle): host, CPU, memory, disks, network, processes, sensors, GPUs and batteries, with per-second rates. Linux is implemented; other platforms return `SYSINFO_E_UNSUPPORTED`.

Add it to `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep("sysinfo", "0.1.1");
}
```

```mettle
import "std/io";
import "std/time";
import "sysinfo";

fn main() -> int32 {
  var s: Sysinfo;
  sysinfo_open(&s, (uint32)SYSINFO_ALL);
  time_sleep_ms(1000);
  sysinfo_refresh(&s, (uint32)(SYSINFO_CPU | SYSINFO_MEM));
  println("cpu {s.cpu.total.busy}%  mem {s.mem.used_pct}%");
  sysinfo_close(&s);
  return 0;
}
```

The API reference is in [docs/api.md](docs/api.md).

## License

Apache-2.0. See [LICENSE](LICENSE).
