#!/bin/sh
# every float32 input of each named std/math/f32 function in the four rounding modes, against
# MPFR wherever it differs from the correctly rounded double narrowed or that double is a
# float32 midpoint: f32_all.sh name... (each name takes minutes)
set -eu

root=$(cd "$(dirname "$0")/../.." && pwd)
mettle=${METTLE:-$root/bin/mettle}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
here=$root/tests/math

cc -O2 -o "$work/check" "$here/f32_check.c" -lmpfr -lgmp -lm
failed=0
for name in "$@"; do
  cat > "$work/scan.mettle" <<SCAN
import "std/io";
import "std/fenv";
import "std/math/correct";

fn midpoint(wide: float64) -> bool {
  var bits: int64 = f64_bits(wide) & 0x7FFFFFFFFFFFFFFF;
  var exponent: int64 = bits >> 52;
  if (exponent >= 897) { return (bits & 0x1FFFFFFF) == 0x10000000; }
  if (exponent < 873) { return false; }
  var place: int64 = 925 - exponent;
  var significand: int64 = (bits & 0x000FFFFFFFFFFFFF) | 0x0010000000000000;
  return (significand & (((int64)2 << place) - 1)) == ((int64)1 << place);
}

fn main() -> int32 {
  for mode in 0..4 {
    fe_set_round((uint32)mode);
    var b: uint64 = 0;
    while (b < (uint64)4294967296) {
      var x: float32 = f32_from_bits((uint32)b);
      var result: float32 = f32_$name(x);
      if ((b & 0x7FFFFFFF) > 0x7F800000) {
        if (result == result) { println("$name {mode} {b} {bits_from_f32(result)}"); }
      } else {
        var wide: float64 = $name((float64)x);
        var narrowed: float32 = (float32)wide;
        var same: bool = bits_from_f32(result) == bits_from_f32(narrowed) ||
          (result != result && narrowed != narrowed);
        if (!same || (mode == 0 && midpoint(wide))) {
          println("$name {mode} {b} {bits_from_f32(result)}");
        }
      }
      b = b + 1;
    }
  }
  println("end 0 0 0");
  return 0;
}
SCAN
  "$mettle" --release --stdlib "$root/stdlib" --build "$work/scan.mettle" -o "$work/scan" \
    > /dev/null
  if ! "$work/scan" | "$work/check" > "$work/out"; then failed=1; fi
  sed "s/^checked/$name checked/" "$work/out"
done
exit $failed
