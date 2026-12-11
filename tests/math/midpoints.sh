#!/bin/sh
# float32 inputs whose double result lands on a float32 midpoint, with the side mpfr gives, for
# the lists in std/math/f32: midpoints.sh name... (each name scans all 2^32 inputs)
set -eu

root=$(cd "$(dirname "$0")/../.." && pwd)
mettle=${METTLE:-$root/bin/mettle}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
here=$root/tests/math

cc -O2 -o "$work/side" "$here/midpoints.c" -lmpfr -lgmp -lm
for name in "$@"; do
  cat > "$work/scan.mettle" <<SCAN
import "std/io";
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
  var b: uint64 = 0;
  while (b < (uint64)4294967296) {
    if ((b & 0x7F800000) != 0x7F800000) {
      var x: float32 = f32_from_bits((uint32)b);
      var wide: float64 = $name((float64)x);
      if (midpoint(wide)) { println("$name {b} {f64_bits(wide)}"); }
    }
    b = b + 1;
  }
  return 0;
}
SCAN
  "$mettle" --release --stdlib "$root/stdlib" --build "$work/scan.mettle" -o "$work/scan" > /dev/null
  "$work/scan" | "$work/side"
done
