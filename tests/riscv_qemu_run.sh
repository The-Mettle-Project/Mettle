#!/bin/sh
set -u

dir="${1:-}"
if [ -z "$dir" ] || [ ! -f "$dir/manifest.txt" ]; then
  echo "usage: riscv_qemu_run.sh <image_dir-with-manifest.txt>"
  exit 2
fi

for xlen in 32 64; do
  var="METTLE_RISCV${xlen}_QEMU"
  eval "qemu=\${$var:-qemu-system-riscv$xlen}"
  if ! command -v "$qemu" >/dev/null 2>&1; then
    echo "SKIP: no $qemu emulator found"
    exit 64
  fi
done

tr -d '\r' < "$dir/manifest.txt" | while IFS=' ' read -r image expect xlen; do
  [ -n "$image" ] || continue
  bin="$dir/$image.bin"
  if [ ! -f "$bin" ]; then
    echo "  MISS $image ($bin)"
    exit 1
  fi
  var="METTLE_RISCV${xlen}_QEMU"
  eval "qemu=\${$var:-qemu-system-riscv$xlen}"
  timeout 30 "$qemu" -M virt -bios none -display none -serial null \
    -monitor none -kernel "$bin" </dev/null >/dev/null 2>&1
  got=$?
  want=$((expect & 255))
  if [ "$got" -eq "$want" ]; then
    echo "  PASS $image -> $got"
  else
    echo "  FAIL $image -> $got (expected $want)"
    exit 1
  fi
done
exit $?
