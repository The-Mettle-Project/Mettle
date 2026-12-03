#!/bin/sh
set -u

dir="${1:-}"
if [ -z "$dir" ] || [ ! -d "$dir" ]; then
  echo "usage: riscv_io_run.sh <dir>"
  exit 2
fi

qemu="${METTLE_RISCV64_USER_QEMU:-}"
if [ -z "$qemu" ]; then
  if command -v qemu-riscv64 >/dev/null 2>&1; then
    qemu="qemu-riscv64"
  elif [ -x "$HOME/.local/opt/qemu-user/bin/qemu-riscv64" ]; then
    qemu="$HOME/.local/opt/qemu-user/bin/qemu-riscv64"
  fi
fi
if [ -z "$qemu" ]; then
  echo "SKIP: no qemu-riscv64 emulator found"
  exit 64
fi

fail=0
for exe in "$dir"/*.elf; do
  [ -f "$exe" ] || continue
  name=$(basename "$exe" .elf)
  exp="$dir/$name.out"
  [ -f "$exp" ] || continue
  chmod +x "$exe"
  got=$(timeout 30 "$qemu" "$exe" 2>/dev/null)
  want=$(cat "$exp")
  if [ "$got" = "$want" ]; then
    echo "  PASS $name"
  else
    echo "  FAIL $name (stdout mismatch)"
    fail=1
  fi
done
exit $fail
