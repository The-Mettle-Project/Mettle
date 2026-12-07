# A neural net that learns a spiral

`spiral.mettle` trains a 205-weight network to separate the two arms of a
spiral and draws what it has learned in the terminal while it trains. The file
is 176 lines and holds no derivative code.

![The trained network's map of the plane, with the 192 training points](spiral.png)

```bash
mettle --release --build examples/spiral/spiral.mettle -o spiral.exe
```

```bash
spiral.exe
```

```text
epoch 480 of 480   loss 0.009056
192 of 192 points on the right side, 92160 gradients in 1.860603 s
```

The picture needs a terminal with 24-bit color, 72 columns and 38 rows.

## What the compiler does with the file

```mermaid
flowchart TD
  src[spiral.mettle] --> grad["grad(loss): std/meta reads the optimized IR of loss and writes its derivative as Mettle"]
  grad --> fd[the derivative is compared with finite differences on every weight]
  src --> thm[theorem every_point_once: proved for every pair of indices]
  src --> prove["prove in shade: proved for every float64, NaN included"]
  src --> bounds[a loop that runs past its array stops the build]
  fd --> build[assembler and linker inside mettle]
  thm --> build
  prove --> build
  bounds --> build
  build --> exe[spiral.exe: 81,920 bytes, imports kernel32.dll and nothing else]
```

`grad` is a function in `std/meta`, written in Mettle. The compiler runs it
during the build. `mettle expand examples/spiral/spiral.mettle` prints the 708
lines it wrote for `loss`. The gradient comes back as a `Net`, so
`g.d_net.mid_weight[7]` is the slope of the loss along that weight.

The build takes 2.5 seconds, checks included.

## Three ways to break it

Each of these is a one-token edit, and each stops the build.

`visit` walks the 192 points with a stride of 77. With a stride of 78, some
points are visited twice per epoch and some never:

```text
error: theorem `every_point_once`: auto could not close the goal; with the definitions unfolded so far it fails at i = 28, j = 156
      |- (((i * 78) %u 192) != ((j * 78) %u 192))
```

`shade` turns a score into a color level. With its first test written as
`if (s < 0.0)`, a NaN passes both tests and reaches the cast:

```text
error: prove in `shade` does not hold; it fails at strength = -nan, full = 0
```

With `in_weight` declared as `float64[23]`:

```text
error[M0117]: This loop goes out of bounds: it reaches index 23 of `net.in_weight`, which holds 23 elements
```

## The test runs inside the compiler

```bash
mettle test examples/spiral/spiral.mettle
```

```text
running 1 test (compile-time interpreter, no codegen)
test a_step_lowers_the_loss ... ok
```

The interpreter runs two training steps, generated derivative included, and
checks the heap afterward. `defer ad_release();` frees the tape `grad` keeps
between calls. Without that line the test reports six leaks in `std/meta`.

## Numbers

Measured on Windows x64. A run is 480 epochs over 192 points, which is 92,160
gradients of the whole network, plus 120 drawn frames. It takes 1.86 to 1.87
seconds with the output sent to a file.
