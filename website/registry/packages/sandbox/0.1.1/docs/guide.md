# Guide

## Defaults

`sandbox_policy_init` gives a policy with these limits:

- New user, mount, PID, network, IPC, UTS and cgroup namespaces.
- The caller's uid and gid, mapped into the user namespace, with no supplementary groups.
- No network except a loopback device.
- A PID namespace with a small init as PID 1.
- The host's files, or with mounts an empty read-only root holding only the listed mounts.
- Every capability dropped and `no_new_privs` set.
- An environment of `PATH` only.
- Only descriptors 0, 1 and 2 reach the program.
- A new session, and the program is killed when the parent dies.

## Setup order in the child

```mermaid
flowchart TD
  A[clone into new namespaces] ==> B[parent-death signal]
  B ==> C[setgroups deny, uid_map, gid_map]
  C ==> D[hostname]
  D ==> E[loopback up]
  E ==> F[mounts: private root, new root, pivot_root]
  F ==> G[PID 1 init forks the program]
  G ==> H[rlimits]
  H ==> I[session, stdio, close-on-exec, chdir]
  I ==> J[capabilities]
  J ==> K[no_new_privs]
  K ==> L[Landlock]
  L ==> M[seccomp]
  M ==> N[execve]
```

Seccomp loads last so setup itself is not filtered. A failure at any step ends the child before the program runs; `sandbox_spawn` returns `-errno` and sets `failed_step` to the matching `SANDBOX_STEP_*`.

## Policy files

`sandbox_policy_parse` reads one directive per line. Blank lines and text after `#` are ignored. Numbers may end in K, M or G; `unlimited` means no limit.

```text
preset strict | build DIR | network-client   (resets the policy; put it first)
share net ipc uts pid user mount cgroup       (keep the host's namespaces)
ids UID GID
hostname NAME
env NAME=VALUE
cwd DIR
rlimit cpu|fsize|data|stack|core|nproc|nofile|memlock|as SOFT [HARD]
keep-cap NUMBER...
mount system
mount ro SRC [DEST]      mount rw SRC [DEST]
mount tmpfs DEST [SIZE]  mount proc DEST  mount dev DEST  mount dir DEST
mount symlink TARGET DEST
seccomp default allow|kill|trap|log|errno N
seccomp allow NAME...    (also @basic, @process, @network-client)
seccomp kill NAME...     seccomp errno N NAME...
landlock system
landlock path PATH RIGHTS        (RIGHTS: read, exec, write, all, joined by ',')
landlock port N connect|bind|connect,bind
landlock strict
```

The policy keeps views into the text, so the text must live as long as the policy.

## Landlock ABI levels

ABI 1 (Linux 5.13) has file rights, ABI 2 adds rename and link across directories, ABI 3 truncate, ABI 4 TCP ports, ABI 5 device ioctl and ABI 6 scopes for abstract unix sockets and signals. On ABI 1 renaming or linking a file into another directory is always refused.

## Requirements

- Unprivileged user namespaces must be enabled in the kernel.
- The parent must be single-threaded when it calls `sandbox_spawn`.
- Supplementary groups are not mapped; they show as `nogroup` inside.
