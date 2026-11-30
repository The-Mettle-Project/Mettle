#!/bin/sh
set -e
NM=$1
OBJCOPY=$2
OBJECT=$3
LIST="$OBJECT.defaults"
"$NM" --defined-only -g "$OBJECT" | awk 'NF == 3 { print $3 }' | sort -u > "$LIST"
"$OBJCOPY" --weaken-symbols="$LIST" "$OBJECT"
rm -f "$LIST"
