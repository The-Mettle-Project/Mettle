# sandbox

Run a program, a function or the current process under a policy that limits what it can see and do: namespaces, mounts, rlimits, capabilities, Landlock and seccomp. Written in Mettle on raw Linux system calls.

Add it with `mbuild get sandbox`, then:

```mettle
import "sandbox/sandbox";

fn main() -> int32 {
  var p: SandboxPolicy;
  sandbox_policy_init(&p);
  sandbox_mount_system(&p.mounts);

  var argv: string[2] = ["/bin/echo", "hello"];
  var c: SandboxChild;
  if (sandbox_spawn(&p, argv, &c) < 0) { return 1; }
  var st: SandboxStatus;
  sandbox_wait(&c, &st);
  sandbox_policy_free(&p);
  return st.code;
}
```

API reference: [docs/api.md](docs/api.md). Defaults and policy file syntax: [docs/guide.md](docs/guide.md).

## License

Apache-2.0
