# Differential miscompile fuzzer

`fuzz.py` generates random programs free of undefined behaviour, builds each at
debug, `-O`, `--release` and `--safe --release`, runs them, and reports any exit
code that differs from the debug build. The optimizer runs only at `-O` and
`--release`, so debug is the reference. A program that builds at debug and fails
to build in another mode is reported too.

The nightly job runs it with `METTLE_MIR_VERIFY`, `METTLE_REGALLOC_VERIFY` and
`METTLE_RA_COALESCE_CHECK` set, so a malformed backend function fails the
build and leaves a reproduction bundle in `METTLE_ICE_DIR`.

## Running it

Build the compiler with `build.bat`, then:

```sh
python tools/fuzz/fuzz.py --count 500
python tools/fuzz/fuzz.py --count 500 --start 1000
```

The first run covers seeds 1 to 500. A failing seed is written to
`tools/fuzz/repros/<seed>.mettle` with the seed in its header, and
`python tools/fuzz/genprog.py <seed>` regenerates it. A seed reproduces only
with the generator version that made it, so keep the repro file.

## Files

`genprog.py` writes the programs. `main` computes an int64 accumulator masked
to 40 bits after every step, so signed overflow cannot happen. Version 1
generated only int64 shapes. Version 2 adds shapes tied to past bug classes and
SIMD recognizers: float scalars, arrays and calls with exactly representable
values, so a vectorized reduction gives the same result in any order; SIMD
kernel helpers that take pointers (sum, dot and map over f32, f64, int32 and
uint8, and int32 matmul); structs passed by value; uint32 and int32 division,
modulo and shifts; byte maps and dots; globals with `@pure` readers;
decorators; range loops; helpers with several parameters; and occasional very
large `main` functions that reach the MIR size limit. The module docstring
gives the determinism rules.

`fuzz.py` runs the comparison. On a divergence it rebuilds the release binary
under `METTLE_SKIP_PASS`, first skipping every SIMD pass, then every known
pass, then bisecting to one pass. `[pass=simd_byte_map]` in the report means
skipping that pass alone makes release agree with debug, and
`[mir pass=mir_cse_loads]` names a MIR pass the same way. `[backend/codegen]`
means the divergence remains with every IR pass and every optional MIR pass
off.

`irexec.py` interprets the `--dump-ir` output for the version 1 int64 subset.
Run the optimized IR through it to separate bug classes when pass bisection
does not settle the cause.

`reduce.py` shrinks a failing source with ddmin, holding the debug exit code
fixed so each step keeps the program's meaning. Its temporary files carry the
process id, so several can run at once.

## Skipping passes

`METTLE_SKIP_PASS="sroa,simd_dot_i8,14"` skips passes by name or by fixpoint
index. It covers the fixpoint passes and the named stages: the float
vectorizers, `auto_vectorize`, `outer_vectorize`, the SLP and dot passes, and
`hoist_pure_calls`. The MIR passes between lowering and register allocation
skip by name too, such as `mir_cse_loads` and `mir_rotate_loops`; `fuzz.py`
lists them all. `mir_place_const_pool` is required and never skips.

## History

The fuzzer was built on 2026-05-26. Its first sweep found about 13% of seeds
miscompiling, from three bugs: the loop unroller's exit jump, symbol alias
coalescing in the backend, and removal of empty nested if diamonds. After the
fixes, 1000 seeds ran clean.

Generator version 2 and pass bisection arrived on 2026-06-09. The first sweep
of 40 seeds found 11 divergences from at least three bug classes:
`simd_byte_map`, `simd_sum_u8`, and a release codegen fault independent of the
IR passes.
