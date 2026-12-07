# Register randomization with @regalloc

`chacha.mettle` is the ChaCha20 block function from RFC 8439 with its own
register allocator. `diversify` colours every function in the program, and the
register each value lands in depends on `SEED`. Change the seed and the cipher
compiles to different machine code that computes the same stream.

```bash
mettle --build --release examples/regalloc/chacha.mettle -o chacha.exe
```

```bash
chacha.exe
```

```text
RFC 8439 block: 16 of 16 words match
1000000 blocks, folded: 471041638
```

The first line checks one block against the test vector in RFC 8439 section
2.3.2. The second XORs one word from each of a million blocks, and a Python
reference gives 471041638.

## How the allocator runs

```mermaid
flowchart LR
  live[liveness, interference, coalescing] --> graph[AllocGraph]
  graph --> simplify[simplify: low degree first, then cheapest spill per neighbour]
  simplify --> select[select: hint if free, else a seeded draw]
  select --> mask{register in the vreg's mask?}
  mask -- no --> stop[build stops, naming diversify]
  mask -- yes --> verify[MIR allocation verifier]
  verify -- two live values share a register --> stop
  verify -- passes --> encode[encode]
```

The compiler computes liveness, builds the interference graph, coalesces moves
and hands `diversify` an `AllocGraph`. Each `AllocVreg` carries the registers it
may use (`allowed`), the ones that cost a save (`saved`), its spill cost, a
coalescing hint and its neighbours. `diversify` returns one register per vreg,
or -1 to spill it.

Simplify is the same as `chaitin_briggs` in `std/regalloc`. It removes vregs
with fewer neighbours than registers first. When none is left, it removes the
vreg with the lowest spill cost per neighbour as a spill candidate.

Select pops that stack and gives each vreg a register none of its coloured
neighbours holds. A vreg whose hint is free takes the hint, so coalesced moves
stay coalesced. Every other vreg draws from its free caller-saved registers, or
from its free callee-saved registers when no caller-saved one is free. The draw
is splitmix64 over the seed, the function's name and the vreg number, so one
seed always builds the same binary.

Spreading values over registers this way is the register reassignment of
Pappas et al., "Smashing the Gadgets" (2012), done at compile time. A gadget
found in one build moves its values through different registers in the next.

## Three seeds on one machine

Measured on Windows x64 with `METTLE_REGALLOC_TRACE=1`, which prints what each
allocation kept and spilled.

`chacha_block` has 344 vregs, and 22 values are live at its peak. The built-in
allocator and `chaitin_briggs` spill 26 of them. Seeds 1 and 2 spill 27, and
seed 3 spills 26. `main` is the only other function the graph allocator colours
in this program.

The seed 1 and seed 2 binaries differ in 11,103 of their 29,696 bytes, and seed
1 and seed 3 differ in 11,052. Each seeded binary is 512 bytes larger than the
built-in allocator's 29,184.

A million blocks take 164 to 183 ms in every build, timed interleaved over five
rounds. The spread inside one build is as wide as the spread between builds.

The build takes 204 ms, against 63 ms with the built-in allocator. `diversify`
runs in the compile-time interpreter, and its simplify is quadratic in vregs.

## The verifier

The compiler trusts no assignment. A register outside the vreg's mask stops the
build, and the MIR allocation verifier recomputes liveness over the finished
code. Give every vreg the lowest register it allows and the build stops:

```text
error: '@diversify' wrote a wrong assignment: two entry-live values share a register at instruction 0 (v0, v1) in function 'chacha_block'
```

A function too large for the graph allocator keeps the built-in linear scan, so
`diversify` never sees it. [Known limitations](../../docs/known-limitations.md)
lists it.
