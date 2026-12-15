# Translation validation

`--verify` holds the optimizer to the standard the optimizer holds your code
to. After every pass, on every function the pass changed, it runs the IR from
before and the IR from after on the same generated inputs and compares what
they did.

```bash
mettle --verify --build program.mettle
```

`--verify` implies `-O`.

## What it checks

Each changed function is executed on six input sets in the
[compile-time interpreter](testing.md), before the pass and after it. Matching
behavior validates that application of that pass. Differing behavior is a
miscompile, caught at the moment it is introduced.

The claim "this optimization is correct" is not accepted from the optimizer on
its own authority.

A changed function whose IR is integer code is first handed to the SMT
solver, which proves the code before and after the pass agree on every input
and every starting memory: the same traps, the same return value, and the
same bytes at every address outside the function's own locals when it
returns. A proof validates the application without running anything, and the
summary counts proofs apart from runs:

```text
translation validation: no divergence in the 53 pass applications validated on 6 input sets each, and 7 applications or functions not validated
  proved: 49 of the validated applications hold for every input, by SMT proof with a checked refutation
```

Loops are proved in step. At each loop header, every variable that either
side writes in the loop and reads again takes one unknown value shared by
both sides, and memory takes one unknown array. The solver proves that both
sides reach the header together on entry and on every back edge, with equal
values and equal memory, and that the code after the loop agrees from that
shared state. By induction on the iteration count the two runs stay equal.
A pass that changes a loop's shape, such as unrolling or vectorizing it,
leaves the two sides out of step, and the application goes to the input sets.

A call to a function without a body, such as a print or `malloc`, is an event,
and so is a call to a function with a loop, which the validator does not
inline.
The k-th event on both sides returns the same unknown result, may trap the
same way, and leaves the same unknown memory, except for locals whose address
never reached a call. The solver proves that both sides make the same k-th
call, under the same condition, with the same arguments and the same memory
outside those locals, and the same number of calls in all. A function whose
number of calls before some point depends on the path taken is not proved.
A string literal is a fixed unknown address. A call to a function already
being inlined on the way to it, such as a recursive call, is an event too.

A claim with float arithmetic is first tried with each float addition,
subtraction, multiplication, division, square root and conversion as an
unknown function of its operands, the same function on both sides. A proof
there holds for real IEEE arithmetic, since that is one choice of the unknown
functions. When that query does not prove the claim, the solver encodes the
float operations as IEEE 754 circuits and tries again, so a disagreement it
reports comes from the exact formula.

When the solver finds a disagreement in loop-free code, the interpreter runs
the solver's input first, so a real miscompile is reported with a concrete
run. Code with indirect calls, vector instructions or block copies larger than
256 bytes goes straight to the input sets. See [Proofs](proofs.md).

## Reference twins

The same machinery checks a claim the program makes about itself. A function
may name a slower function it is supposed to agree with:

```mettle
fn abs_slow(x: int32) -> int32 {
  if (x < 0) { return 0 - x; }
  return x;
}

fn abs_fast(x: int32) -> int32 reference abs_slow {
  var m: int32 = x >> 31;
  return (x + m) ^ m;
}
```

Every build runs both on generated inputs and compares them. Agreement costs a
line under `--report-twins`; disagreement is `error[T0001]` with the input that
shows it, and the build stops. A pair the prober cannot generate inputs for is
`warning[T0002]` and stays loud, because a check that did not run must not read
as one that passed.

Under `--verify` the pair is checked again after the optimizer, against the
reference as it was before any pass touched it, so a pass that breaks the fast
one is caught by the reference the program already supplied. The reference
itself is swept as dead code when nothing calls it, so a program pays for the
check at build time and nothing at run time.

This is a differential test and it says so: agreement on generated inputs is
evidence, not equivalence. `reference` is a contextual keyword and sits on the
signature line.

## A clean run

```text
translation validation: OK - 70 pass applications validated on 6 input sets each
```

The count is pass applications, one per pass per function that pass touched.

## A caught miscompile

```text
verify: MISCOMPILE CAUGHT: pass 'sroa' changed the observable behavior of
function 'total'
  counterexample (input set 2): total(7)
  divergence: return value was 28, is now 21
  action: pre-pass IR restored; 'sroa' quarantined for 'total'; compilation
  continues from validated IR
```

Four things happen, in order. The pass is named. A runnable counterexample is
printed, the call with the arguments that exposed it, where a pointer argument
shows as `<buf:N elems>` and a string as `<string:N>`. The divergence is
stated: a changed return value, a changed global, a changed buffer, or a
changed sequence of calls out to `extern` functions. Then the compiler
restores the pre-pass IR, quarantines that pass for that function only, and
carries on.

The build finishes. The binary is correct, and it is built from IR that
validated. The summary counts what was caught:

```text
translation validation: 1 MISCOMPILE CAUGHT & QUARANTINED (69 validated)
```

## What it skips

Some functions cannot be executed, and the summary says which and why:

```text
  not validated: read_config (no executable inputs (traps/fuel on all sets))
```

The interpreter models memory, strings, structs, globals, and closures. It
stops at calls into foreign code whose behavior it cannot know, at inline
assembly, and at anything that reads the operating system. It also stops when
a function exhausts its step budget on every input set.

The word OK appears only when every application was validated and every
function was covered. A run that skipped anything says how much it left out,
so a run that validated little does not look like a run that validated
everything:

```text
translation validation: no divergence in the 12 pass applications validated on 6 input sets each, and 40 applications or functions not validated
```

## What it cannot see

Validation compares observable behavior on generated inputs. Three limits follow
from that.

Inputs are generated, so a bug that needs one specific value may go unseen. The
input sets are small and structured rather than exhaustive.

Behavior reached only through an `extern` pointer's bytes is invisible, because
the interpreter does not know what is behind that pointer.

The comparison is exact, so a kernel that approximates on purpose reads as a
divergence. `simd_exp_f32` and `simd_silu_f32` evaluate a polynomial where the
scalar loop called `expf`, and validation quarantines them for the functions
they touch. The build stays correct; it loses those two kernels while `--verify`
is on.

## Cost

Every changed function is executed twelve times, so `--verify` is far slower
than a normal build. It is a tool for a suspicious build or a bisect, not for
every compile.

`METTLE_VERIFY_STATS=1` prints where the time went:

```text
  verify stats: snapshots 15000 ms (77 copies, 433 cache hits), machine setup
  0 ms, before-runs 109000 ms (420), after-runs 16000 ms (420)
```

## Bisecting to a pass

When you have a miscompile and want to know which pass caused it,
`METTLE_SKIP_PASS` turns passes off by name or numeric id:

```bash
METTLE_SKIP_PASS=sroa mettle --release --build program.mettle
```

It takes a comma-separated list, and the names cover both the fixpoint passes
and the named-sequence stages such as the vectorizers and SLP. Turn suspects
off until the program is correct, and the last one you turned off is the
culprit.

`--verify` usually finds it for you first, and with a counterexample attached.

## See also

- [Compile-time execution](testing.md)
- [Compilation](compilation.md)
- [ML-driven IR optimization](ml-opt.md)
- [Rewrite rules](rewrite-rules.md), which put the same check behind
  identities you write yourself
