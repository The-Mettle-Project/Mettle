# alph

alph is an Erlang-style actor runtime for [Mettle](https://github.com/The-Mettle-Project/Mettle) whose actors span cores, GPUs, machines and microcontrollers. it runs each job where it will finish first: on this core, another core, a GPU, another machine or a board on a serial line, and the same source builds for a microcontroller with no OS.

on an AMD Ryzen 7 8845HS a round trip between two actors takes 30 ns on one core, 160 ns between two cores and 5.2 µs between two processes over UDP on loopback, and a link streams 47 million messages a second. [docs/bench.md](docs/bench.md) has every workload beside C, Go, Rust and Node, and `bench/` has the programs.

## install

add it to `mbuild.mettle`:

```mettle
fn project() {
  mb_package("app", "0.1.0");
  mb_flags("-I,.mbuild/deps/alph/ports/host");  // alph's port for x86-64 linux
  mb_profile("release");
  mb_set("stack-trace", "true");  // -s, so alph can catch a failed check
}

fn deps() {
  mb_dep("alph", "v0.7.1");
}
```

then `import "alph/actor/actor";` and `mbuild run`. `mbuild new app --from alph` writes this file and a program with one actor.

with the compiler alone, build with `-s` and name a port with `-I` (`ports/host` for x86-64 linux):

```bash
mettle --build -s --release main.mettle -I ../alph/ports/host -o main
```

a program that starts no thread can put `-I ../alph/ports/solo` before the port: no gate then takes a lock, and a rule stops the build if anything the program calls can start a thread. `-I ../alph/ports/lean` there drops watching a node, ending an actor from outside, waiting for room and urgent actors from every turn, and its rule stops the build if the program can do any of them.

## example

```mettle
import "std/io";
import "alph/actor/actor";

const ADD: Word = 1;

struct Counter {
  total: Word;
}

fn counter(a: AlphActor*, m: AlphMsg*) -> Word {
  var c = (Counter*)a->state;
  c->total += m->arg;
  if (c->total >= 6) {
    println("total {c->total}");
    a->node->stop();
  }
  return 0;
}

var g_node: AlphNode;
var g_actors: AlphActor[4];
var g_mail: AlphMsg[32];

fn main() -> int32 {
  var c: Counter = { total: 0 };
  g_node.init(g_actors, g_mail);
  var pid = g_node.spawn(&counter, (rawptr)&c);
  for i in 1..4 {
    g_node.send(pid, ADD, (Word)i);
  }
  g_node.run();
  return 0;
}
```

## docs

- [docs/start.md](docs/start.md): guide
- [docs/reference.md](docs/reference.md): API reference
- [docs/hardware.md](docs/hardware.md): bringing alph up on a Pico 2
- [docs/bench.md](docs/bench.md): benchmarks

## license

Apache-2.0. see [LICENSE](LICENSE).
