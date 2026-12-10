#!/bin/sh
# std/math against mpfr in four rounding modes: run.sh [x86_64|aarch64|riscv64|riscv32] [soft|hard]
set -eu

root=$(cd "$(dirname "$0")/../.." && pwd)
mettle=${METTLE:-$root/bin/mettle}
target=${1:-x86_64}
floats=${2:-soft}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
here=$root/tests/math

# exit 64 says a tool is missing, so the test suite can skip
printf '#include <mpfr.h>\n' | cc -E - > /dev/null 2>&1 || {
  echo "mpfr headers not found"
  exit 64
}

cc -O2 -o "$work/oracle" "$here/oracle.c" -lmpfr -lgmp -lm
cc -O0 -frounding-math -o "$work/oracle_check" "$here/oracle_check.c" -lm

# the oracle must pass results ieee 754 makes exact and catch each one bit off
"$work/oracle_check" | "$work/oracle" > /dev/null || {
  echo "oracle rejects exact results"
  exit 2
}
"$work/oracle_check" nudge | "$work/oracle" |
  awk '$2 ~ /^(nearest|zero|down|up)$/ && $3 != $5 { bad = 1 } END { exit bad }' || {
  echo "oracle misses results one bit off"
  exit 2
}

case $target in
  x86_64)
    "$mettle" --release --stdlib "$root/stdlib" --build "$here/drive.mettle" -o "$work/drive"
    run=""
    ;;
  aarch64)
    command -v qemu-aarch64 > /dev/null || {
      echo "qemu-aarch64 not found"
      exit 64
    }
    "$mettle" --release --stdlib "$root/stdlib" --emit-arm64 "$here/drive.mettle" \
      -o "$work/drive"
    chmod +x "$work/drive"
    run="qemu-aarch64"
    ;;
  riscv64 | riscv32)
    bits=${target#riscv}
    command -v "qemu-riscv$bits" > /dev/null || {
      echo "qemu-riscv$bits not found"
      exit 64
    }
    isa=""
    if [ "$floats" = hard ]; then isa="--isa rv${bits}imafdc"; fi
    # shellcheck disable=SC2086
    "$mettle" --release $isa --stdlib "$root/stdlib" --target "riscv$bits-linux" \
      "$here/drive.mettle" --build -o "$work/drive"
    run="qemu-riscv$bits"
    ;;
  *)
    echo "unknown target $target"
    exit 2
    ;;
esac

$run "$work/drive" > "$work/lines"
"$work/oracle" "$here/bounds.txt" < "$work/lines"
