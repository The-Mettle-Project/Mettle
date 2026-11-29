# API

Every call returns 0 or a count on success and a negated errno on failure, unless noted.

## Policy

```
fn sandbox_policy_init(p: SandboxPolicy*)
fn sandbox_policy_free(p: SandboxPolicy*)
fn sandbox_policy_share(p: SandboxPolicy*, ns: int64)
fn sandbox_policy_ids(p: SandboxPolicy*, uid: int64, gid: int64)
fn sandbox_policy_hostname(p: SandboxPolicy*, name: string)
fn sandbox_policy_env(p: SandboxPolicy*, entry: string) -> int64
fn sandbox_policy_cwd(p: SandboxPolicy*, dir: string)
fn sandbox_policy_rlimit(p: SandboxPolicy*, resource: int32, soft: uint64, hard: uint64) -> int64
fn sandbox_policy_keep_caps(p: SandboxPolicy*, mask: uint64)
fn sandbox_policy_stdio(p: SandboxPolicy*, stdin_mode: int32, stdout_mode: int32, stderr_mode: int32)
fn sandbox_policy_seccomp(p: SandboxPolicy*, f: SandboxSeccomp*)
fn sandbox_policy_landlock(p: SandboxPolicy*, l: SandboxLandlock*)
fn sandbox_policy_own_seccomp(p: SandboxPolicy*, default_action: uint32) -> SandboxSeccomp*
fn sandbox_policy_own_landlock(p: SandboxPolicy*) -> SandboxLandlock*
fn sandbox_policy_parse(p: SandboxPolicy*, text: string, bad_line: int64*) -> int64
```

- `sandbox_policy_init` sets the secure defaults.
- `sandbox_policy_free` releases what the policy owns.
- `sandbox_policy_share` keeps the host's namespaces of the given `SANDBOX_NS_*` kinds.
- `sandbox_policy_ids` sets the uid and gid the program sees.
- `sandbox_policy_hostname` sets the hostname inside the UTS namespace.
- `sandbox_policy_env` adds a `NAME=value` entry; the first call replaces the default `PATH`.
- `sandbox_policy_cwd` sets the working directory.
- `sandbox_policy_rlimit` sets a `SANDBOX_RLIMIT_*` limit.
- `sandbox_policy_keep_caps` keeps the capabilities in the bit mask (default none).
- `sandbox_policy_stdio` sets each standard stream to `SANDBOX_IO_INHERIT`, `SANDBOX_IO_PIPE` or `SANDBOX_IO_NULL`.
- `sandbox_policy_seccomp` and `sandbox_policy_landlock` attach a filter or ruleset that must outlive the spawn.
- `sandbox_policy_own_seccomp` and `sandbox_policy_own_landlock` return the filter or ruleset the policy owns.
- `sandbox_policy_parse` applies policy text; on a bad line it returns `-SANDBOX_EINVAL` and sets `bad_line` (1-based).

Strings given to a policy are kept as views and must live until `sandbox_spawn` returns.

## Presets

```
fn sandbox_preset_strict(p: SandboxPolicy*) -> int64
fn sandbox_preset_build(p: SandboxPolicy*, dir: string) -> int64
fn sandbox_preset_network_client(p: SandboxPolicy*) -> int64
```

- `sandbox_preset_strict` runs host programs that only compute: read-only system directories, 64 MiB private `/tmp`, no network, no new processes.
- `sandbox_preset_build` is strict with `dir` writable at the same path and child processes allowed.
- `sandbox_preset_network_client` is strict with the host network for outgoing connections.

## Mounts

```
fn sandbox_mounts_init(m: SandboxMounts*)
fn sandbox_mounts_free(m: SandboxMounts*)
fn sandbox_mount_system(m: SandboxMounts*) -> int64
fn sandbox_mount_ro(m: SandboxMounts*, src: string, dest: string) -> int64
fn sandbox_mount_rw(m: SandboxMounts*, src: string, dest: string) -> int64
fn sandbox_mount_tmpfs(m: SandboxMounts*, dest: string, size_bytes: uint64) -> int64
fn sandbox_mount_proc(m: SandboxMounts*, dest: string) -> int64
fn sandbox_mount_dev(m: SandboxMounts*, dest: string) -> int64
fn sandbox_mount_dir(m: SandboxMounts*, dest: string) -> int64
fn sandbox_mount_symlink(m: SandboxMounts*, target: string, dest: string) -> int64
```

- With at least one mount the program gets an empty read-only root holding only the listed mounts; with none it sees the host's files.
- `sandbox_mount_system` adds the system directories read-only, plus `/proc`, `/dev` and a private `/tmp`.
- `sandbox_mount_ro` and `sandbox_mount_rw` bind a host path at `dest`; changes through a read-write bind reach the host.
- `sandbox_mount_tmpfs` adds a private tmpfs; size 0 means the kernel default.
- `sandbox_mount_proc` adds `/proc` for the sandbox's PID namespace and needs `SANDBOX_NS_PID`.
- `sandbox_mount_dev` adds a minimal `/dev`.
- `sandbox_mount_dir` adds an empty directory and `sandbox_mount_symlink` a symlink.

Destinations are absolute paths without `.` or `..` parts.

## Seccomp

```
fn SANDBOX_SC_ERRNO(e: int32) -> uint32
fn sandbox_seccomp_init(f: SandboxSeccomp*, default_action: uint32)
fn sandbox_seccomp_free(f: SandboxSeccomp*)
fn sandbox_seccomp_rule(f: SandboxSeccomp*, nr: int64, action: uint32) -> int64
fn sandbox_seccomp_rule_name(f: SandboxSeccomp*, name: string, action: uint32) -> int64
fn sandbox_seccomp_allow(f: SandboxSeccomp*, names: string[..]) -> int64
fn sandbox_seccomp_set(f: SandboxSeccomp*, action: uint32, names: string[..]) -> int64
fn sandbox_seccomp_allow_basic(f: SandboxSeccomp*) -> int64
fn sandbox_seccomp_allow_process(f: SandboxSeccomp*) -> int64
fn sandbox_seccomp_allow_net_client(f: SandboxSeccomp*) -> int64
fn sandbox_seccomp_compile(f: SandboxSeccomp*) -> int64
fn sandbox_seccomp_eval(f: SandboxSeccomp*, nr: int64) -> uint32
fn sandbox_seccomp_load(f: SandboxSeccomp*) -> int64
fn sandbox_syscall_number(name: string) -> int64
```

- `SANDBOX_SC_ERRNO` makes an action that fails the call with errno `e` (1 to 4095). The other actions are `SANDBOX_SC_KILL`, `SANDBOX_SC_TRAP`, `SANDBOX_SC_LOG` and `SANDBOX_SC_ALLOW`.
- `sandbox_seccomp_rule` sets the action for one call number; a later rule for the same number replaces an earlier one.
- `sandbox_seccomp_rule_name` does the same by name and returns 1 when this CPU has no such call.
- `sandbox_seccomp_allow` allows each named call; `sandbox_seccomp_set` gives each named call one action. Names this CPU lacks are skipped.
- `sandbox_seccomp_allow_basic` allows what a single-process program needs: files, memory, signals, time, exit.
- `sandbox_seccomp_allow_process` adds threads and child processes.
- `sandbox_seccomp_allow_net_client` adds client sockets: create, connect, send, receive, options.
- `sandbox_seccomp_compile` builds the BPF program and returns `-SANDBOX_E2BIG` past the kernel's 4096 instructions.
- `sandbox_seccomp_eval` runs the compiled program for one call number and returns the action.
- `sandbox_seccomp_load` loads the program into the current process and sets `no_new_privs`; it cannot be removed.
- `sandbox_syscall_number` returns the call number for a name, or -1.

## Landlock

```
fn sandbox_landlock_abi() -> int64
fn sandbox_landlock_init(l: SandboxLandlock*)
fn sandbox_landlock_free(l: SandboxLandlock*)
fn sandbox_landlock_allow_path(l: SandboxLandlock*, path: string, access: uint64) -> int64
fn sandbox_landlock_allow_port(l: SandboxLandlock*, port: int64, access: uint64) -> int64
fn sandbox_landlock_allow_system(l: SandboxLandlock*) -> int64
fn sandbox_landlock_restrict(l: SandboxLandlock*) -> int64
```

- `sandbox_landlock_abi` returns the kernel's Landlock ABI version, or 0.
- `sandbox_landlock_init` starts a ruleset that refuses every file and TCP right.
- `sandbox_landlock_allow_path` allows `SANDBOX_LL_*` file rights on a path and everything below it.
- `sandbox_landlock_allow_port` allows `SANDBOX_LL_BIND_TCP` or `SANDBOX_LL_CONNECT_TCP` on one port.
- `sandbox_landlock_allow_system` allows read and execute on the system directories.
- `sandbox_landlock_restrict` applies the ruleset to the current process; it cannot be undone.

Rights the kernel lacks are left out. Set `l.strict = 1` to fail with `-SANDBOX_EOPNOTSUPP` instead.

## Running

```
fn sandbox_spawn(p: SandboxPolicy*, argv: string[], out: SandboxChild*) -> int64
fn sandbox_run(p: SandboxPolicy*, f: fn(rawptr) -> int32, arg: rawptr, out: SandboxChild*) -> int64
fn sandbox_apply_self(p: SandboxPolicy*, failed_step: int32*) -> int64
fn sandbox_wait(c: SandboxChild*, st: SandboxStatus*) -> int64
fn sandbox_kill(c: SandboxChild*) -> int64
fn sandbox_close(c: SandboxChild*)
fn sandbox_read(fd: int64, buf: uint8*, n: int64) -> int64
```

- `sandbox_spawn` starts `argv[0]` under the policy; on failure `out->failed_step` names the `SANDBOX_STEP_*` that failed. The caller must be single-threaded.
- `sandbox_run` runs `f(arg)` in a sandboxed copy of this process; its exit code is the return value of `f`.
- `sandbox_apply_self` puts the calling process under the policy, irreversibly. It sets `*failed_step` on error.
- `sandbox_wait` fills `st` with `signaled`, `code` and `signal`; a signal death under a PID namespace shows as code 128 plus the signal.
- `sandbox_kill` ends the sandbox and everything in it.
- `sandbox_close` closes the parent's pipe ends.
- `sandbox_read` reads up to `n` bytes from a child pipe and returns the count, 0 at end.

## Process limits

```
fn sandbox_rlimit_set(resource: int32, soft: uint64, hard: uint64) -> int64
fn sandbox_rlimit_get(resource: int32, soft: uint64*, hard: uint64*) -> int64
fn sandbox_caps_drop(keep: uint64) -> int64
fn sandbox_caps_effective() -> uint64
fn sandbox_caps_last() -> int32
fn sandbox_no_new_privs() -> int64
fn sandbox_no_new_privs_get() -> int64
```

- `sandbox_rlimit_set` and `sandbox_rlimit_get` change and read one limit of the current process.
- `sandbox_caps_drop` keeps only the capabilities in the mask.
- `sandbox_caps_effective` returns the effective set as a mask, or 0 on error.
- `sandbox_caps_last` returns the highest capability number the kernel knows.
- `sandbox_no_new_privs` sets the flag, which cannot be cleared; `sandbox_no_new_privs_get` returns 1 or 0.
