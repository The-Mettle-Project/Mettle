# sysinfo API

Import `sysinfo`. Public names start with `sysinfo_`, `Sysinfo` or `SYSINFO_`. Names with `sysinfo_lx_` belong to the Linux backend. The data types are in `src/sysinfo/types.mettle`, one struct per section. Adding a platform is covered in [backends.md](backends.md).

## Sampler

```mettle
fn sysinfo_open(s: Sysinfo*, what: uint32) -> int32
```
Sets up the sections in `what` and takes a first sample.

```mettle
fn sysinfo_open_at(s: Sysinfo*, what: uint32, root: string) -> int32
```
Reads `/proc`, `/sys`, `/etc`, `/run` and `/usr/share` under `root`; with a root set, statfs, netlink and `nvidia-smi` are skipped.

```mettle
fn sysinfo_refresh(s: Sysinfo*, what: uint32) -> int32
```
Takes a new sample. A section not opened yet is set up first. Returns the first error met; every section still refreshes and sets its own `status`.

```mettle
fn sysinfo_close(s: Sysinfo*)
```
Frees everything. Closing twice is safe and the `Sysinfo` can be opened again.

```mettle
fn sysinfo_signal(pid: int32, sig: int32) -> int32
```
Sends a signal; signal 0 only checks that the process exists. Returns `SYSINFO_E_NOTFOUND` or `SYSINFO_E_PERM` when that is why it failed.

```mettle
fn sysinfo_strerror(code: int32) -> string
```
Short English text for a status code.

## Section flags

`what` is an OR of `SYSINFO_SYSTEM`, `SYSINFO_CPU`, `SYSINFO_MEM`, `SYSINFO_DISK`, `SYSINFO_NET`, `SYSINFO_PROC`, `SYSINFO_SENSORS`, `SYSINFO_GPU` and `SYSINFO_BATTERY`, or `SYSINFO_ALL`. Four extras switch on costly details:

- `SYSINFO_PROC_IO`: per-process I/O, which usually needs root for other users' processes.
- `SYSINFO_PROC_FILES`: per-process open file count.
- `SYSINFO_PROC_SHARED`: per-process shared memory, one more file read per process.
- `SYSINFO_GPU_NVSMI`: runs `nvidia-smi`, which can wake a sleeping NVIDIA GPU.

## Status codes

```
SYSINFO_OK            0
SYSINFO_E_UNSUPPORTED -1   the platform has no backend
SYSINFO_E_INVALID     -2
SYSINFO_E_NOMEM       -3
SYSINFO_E_IO          -4   a section's main source could not be read
SYSINFO_E_NOTFOUND    -5   no such process
SYSINFO_E_PERM        -6
SYSINFO_E_NOTOPEN     -7
```

## Values

- Percentages and per-second values need two samples; they are 0 until the first refresh after open.
- A number that could not be read is `SYSINFO_NA` (-1, or -1.0 for rates and percentages). A temperature is `SYSINFO_NA_TEMP` (-273.15). A string is empty.
- A section whose main source is missing sets `status` to `SYSINFO_E_IO` and leaves its list empty.
- A string stays valid until the second refresh of its section after the one that set it. A pointer to a list entry stays valid until the next refresh of its section.
- A `Sysinfo` is not thread safe: use one per thread, or a lock.
- A process is matched between refreshes by pid and start time, so a reused pid does not inherit CPU time.

## Process helpers

Index arrays refer to positions in `SysinfoProcs.list`, which is sorted by pid. Functions that fill `out` write at most `max` indexes and return the full count.

```mettle
fn sysinfo_proc_index(p: SysinfoProcs*, pid: int32) -> int32
```
Position of `pid` in the list, or -1.

```mettle
fn sysinfo_proc_find(p: SysinfoProcs*, pid: int32) -> SysinfoProc*
```
The process with this pid, or 0.

```mettle
fn sysinfo_proc_children(p: SysinfoProcs*, pid: int32, out: int32*, max: int32) -> int32
```
Direct children of `pid`, in pid order.

```mettle
fn sysinfo_proc_descendants(p: SysinfoProcs*, pid: int32, out: int32*, max: int32) -> int32
```
Every descendant of `pid`, depth first.

```mettle
fn sysinfo_proc_filter_init(f: SysinfoProcFilter*)
```
Makes a filter that keeps everything.

```mettle
fn sysinfo_proc_filter(p: SysinfoProcs*, f: SysinfoProcFilter*, out: int32*, max: int32) -> int32
```
Indexes of the processes that match every field of `f`: `text` (substring of name or command line, any case), `uid`, `ppid` (-1 for any), `state` (0 for any), `min_cpu_pct` and `min_rss`.

```mettle
fn sysinfo_proc_sort(p: SysinfoProcs*, idx: int32*, n: int32, key: int32, descending: bool) -> int32
```
Stable sort of `idx[0..n]` by `SYSINFO_SORT_PID`, `_NAME`, `_CPU`, `_MEM`, `_USER`, `_THREADS`, `_START` or `_IO`. Returns `SYSINFO_E_INVALID` when an index is out of range.
