#!/bin/sh
# proves each gappa script in the four rounding modes: check.sh
set -eu

here=$(cd "$(dirname "$0")" && pwd)
command -v gappa > /dev/null || {
  echo "gappa not found"
  exit 64
}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

for file in "$here"/*.g; do
  for mode in ne zr dn up; do
    sed "s/^@rnd = float<ieee_64, ne>;/@rnd = float<ieee_64, $mode>;/" "$file" > "$work/proof.g"
    if ! gappa "$work/proof.g" > "$work/log" 2>&1; then
      echo "$(basename "$file") $mode: not proved"
      cat "$work/log"
      exit 1
    fi
  done
  echo "$(basename "$file"): proved in ne, zr, dn and up"
done
