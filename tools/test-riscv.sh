#!/usr/bin/env bash
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$ROOT" || exit 2

SOURCES="tests/riscv_encode_test.c src/codegen/binary/riscv_encode.c \
src/codegen/binary/riscv_disasm.c src/codegen/binary/riscv_abi.c \
src/codegen/binary/riscv_vector.c"
BASE=0x80000000

fail=0
skipped=0
built=""

EV="python3 tools/fuzz/evidence.py"
ran_steps=0
skipped_steps=0

seen() {
  local out
  out="$($EV seen "$1")" || return 1
  why="$(printf '%s\n' "$out" | head -1)"
  was="$(printf '%s\n' "$out" | tail -n +2)"
  skipped_steps=$((skipped_steps + 1))
}

world() {
  local name="$1" rc
  shift
  $EV run --name "gate $name" --group world --group esp --text "$*" -- "$@" |
    grep -v '^evidence: ran '
  rc=${PIPESTATUS[0]}
  return "$rc"
}

skipnote() {
  NOTE=""
  if grep -q '^SKIPPED ' "$1"; then
    skipped_steps=$((skipped_steps + 1))
    NOTE=" (skipped: $(grep -m1 '^SKIPPED ' "$1" | sed 's/^SKIPPED [^:]*: //; s/; the output of that pass follows$//'))"
  else
    ran_steps=$((ran_steps + 1))
  fi
}

replay() {
  printf '%s\n' "$was" | while IFS= read -r line; do
    printf '%s (skipped: %s)\n' "$line" "$why"
  done
}

metenv() {
  env | grep '^METTLE_' | grep -v '^METTLE_TEST_' | LC_ALL=C sort
}

STAMP_AT="$(date +%s.%N)"
stamp() {
  local now
  now="$(date +%s.%N)"
  printf 'time: gate %s %.1f\n' "$1" "$(echo "$now - $STAMP_AT" | bc)"
  STAMP_AT="$now"
}

for cc in gcc clang; do
  command -v "$cc" >/dev/null 2>&1 || continue
  exe="$WORK/riscv_encode_test.$cc"
  if ! "$cc" -std=c99 -Wall -Wextra -Werror -g -O0 -Isrc -Iinclude $SOURCES \
        -o "$exe" 2>"$WORK/build.$cc.log"; then
    echo "[encode:$cc] BUILD FAILED"; sed 's/^/    /' "$WORK/build.$cc.log"
    fail=1; continue
  fi
  key="$($EV key --name "encode test run" --file "$exe" --group host)"
  if seen "$key"; then
    echo "[encode:$cc] $was (skipped: $why)"
    built="$exe"
  elif "$exe" >"$WORK/run.$cc.log" 2>&1 && grep -q "RESULT: PASS" "$WORK/run.$cc.log"; then
    line="PASS ($(grep -E '^[0-9]+ passed' "$WORK/run.$cc.log" | tail -1))"
    echo "[encode:$cc] $line"
    $EV record "$key" --data "$line" --name "encode test run" --file "$exe" --group host
    ran_steps=$((ran_steps + 1))
    built="$exe"
  else
    echo "[encode:$cc] FAIL"; tail -30 "$WORK/run.$cc.log" | sed 's/^/    /'
    fail=1
  fi
done
stamp "encode tests"

bits_exe="$WORK/riscv_bits_test"
if ! cc -std=c99 -Wall -Wextra -Werror -O2 -Isrc tests/riscv_bits_test.c \
      src/codegen/binary/riscv_mir_bits.c -o "$bits_exe" \
      2>"$WORK/bits.log"; then
  echo "[known bits] BUILD FAILED"; sed 's/^/    /' "$WORK/bits.log"
  fail=1
elif "$bits_exe" >"$WORK/bits.log" 2>&1; then
  echo "[known bits] PASS ($(tail -1 "$WORK/bits.log"))"
else
  echo "[known bits] FAIL"; tail -20 "$WORK/bits.log" | sed 's/^/    /'
  fail=1
fi
stamp "known bits test"

if [ -z "$built" ]; then
  echo "error: no host C compiler built a passing encoder test" >&2
  exit 1
fi

if ! "$built" --emit-corpus "$WORK" >/dev/null 2>&1; then
  echo "[corpus] FAIL the test could not write its corpus"; exit 1
fi

qemu_disassemble() {
  local raw="$WORK/qemu-monitor.raw"
  printf 'xp/%di %s\nquit\n' "$3" "$BASE" |
    timeout 300 "$1" -M virt ${4:+-cpu "$4"} -bios none -S -display none \
      -serial none -monitor stdio \
      -device "loader,file=$2,addr=$BASE,force-raw=on" >"$raw" 2>/dev/null
  tr -d '\r' <"$raw" |
    LC_ALL=C sed -n -E 's/^0x[0-9a-f]+: +([0-9a-f]{8}|[0-9a-f]{4}) +(.*)$/\1 \2/p' |
    LC_ALL=C sed -E 's/ +# 0x[0-9a-f]+ *$//; s/ +/ /g; s/ +$//' |
    awk '
      BEGIN { swap["bgt"] = "blt"; swap["ble"] = "bge";
              swap["bgtu"] = "bltu"; swap["bleu"] = "bgeu"
              renamed["fmv.x.s"] = "fmv.x.w"; renamed["fmv.s.x"] = "fmv.w.x" }
      {
        word = $1; mnemonic = $2; operands = $3
        if (mnemonic in renamed) mnemonic = renamed[mnemonic]
        if (mnemonic in swap) {
          n = split(operands, part, ",")
          if (n == 3) {
            operands = part[2] "," part[1] "," part[3]
            mnemonic = swap[mnemonic]
          }
        }
        line = word " " mnemonic
        if (operands != "") line = line " " operands
        for (i = 4; i <= NF; i++) line = line " " $i
        print line
      }'
}

QEMU_UNREAD='^[0-9a-f]{8} (sinval\.vma|sfence\.w\.inval|sfence\.inval\.ir|pause|cbo\.[a-z]+|flh|fsh|f[a-z]+(\.[a-z]+)?\.h|fcvt\.h\.[a-z]+)( |\|)'
NAME_ONLY='s/^([0-9a-f]{8} (aes32[a-z]+|sha512s[a-z0-9]+|sm4ed|sm4ks|xperm8)) .*$/\1/'
for xlen in 32 64; do
  image="$WORK/corpus$xlen.bin"
  text="$WORK/corpus$xlen.txt"
  if [ ! -s "$image" ] || [ ! -s "$text" ]; then
    echo "[qemu:rv$xlen] FAIL corpus files missing"; fail=1; continue
  fi
  var="METTLE_RISCV${xlen}_QEMU"
  qemu="${!var:-}"
  if [ -z "$qemu" ] && command -v "qemu-system-riscv$xlen" >/dev/null 2>&1; then
    qemu="qemu-system-riscv$xlen"
  fi
  if [ -z "$qemu" ]; then
    echo "[qemu:rv$xlen] SKIP no qemu-system-riscv$xlen found"; skipped=1; continue
  fi
  count=$(( $(stat -c %s "$image") / 4 ))
  lines=$(wc -l < "$text")
  if [ "$count" -ne "$lines" ]; then
    echo "[qemu:rv$xlen] FAIL corpus has $count words but $lines text lines"
    fail=1; continue
  fi
  key="$($EV key --name "corpus against QEMU" --file "$image" --file "$text" \
    --tool "$qemu" --group tools --group host)"
  if seen "$key"; then
    echo "[qemu:rv$xlen] $was (skipped: $why)"; continue
  fi
  od -An -v -tx4 -w4 "$image" | tr -d ' ' | paste -d' ' - "$text" |
    LC_ALL=C sed -E "$NAME_ONLY" > "$WORK/expected$xlen.txt"
  qemu_disassemble "$qemu" "$image" "$count" \
    "rv${xlen}i,m=on,a=on,f=on,d=on,zicsr=on,zifencei=on,zba=on,zbb=on,zbs=on,zicond=on,zbkb=on,zbc=on,zbkc=on,zbkx=on,zknd=on,zkne=on,zknh=on,zksed=on,zksh=on,zfh=on" |
    LC_ALL=C sed -E "$NAME_ONLY" > "$WORK/qemu$xlen.txt"
  got=$(wc -l < "$WORK/qemu$xlen.txt")
  if [ "$got" -ne "$count" ]; then
    echo "[qemu:rv$xlen] FAIL QEMU printed $got of $count instructions"
    fail=1; continue
  fi
  paste -d'|' "$WORK/expected$xlen.txt" "$WORK/qemu$xlen.txt" |
    LC_ALL=C grep -v -E "$QEMU_UNREAD" > "$WORK/joined$xlen.txt"
  cut -d'|' -f1 "$WORK/joined$xlen.txt" > "$WORK/expected$xlen.txt"
  cut -d'|' -f2 "$WORK/joined$xlen.txt" > "$WORK/qemu$xlen.txt"
  if diff "$WORK/expected$xlen.txt" "$WORK/qemu$xlen.txt" > "$WORK/diff$xlen.txt"; then
    echo "[qemu:rv$xlen] PASS ($count instructions agree with QEMU)"
    $EV record "$key" --data "PASS ($count instructions agree with QEMU)" \
      --name "corpus against QEMU" --file "$image" --file "$text" \
      --tool "$qemu" --group tools --group host
    ran_steps=$((ran_steps + 1))
  else
    bad=$(grep -c '^<' "$WORK/diff$xlen.txt")
    echo "[qemu:rv$xlen] FAIL $bad of $count instructions disagree (< Mettle, > QEMU)"
    head -40 "$WORK/diff$xlen.txt" | sed 's/^/    /'
    fail=1
  fi
done

run_sweeps() {
  local name xlen cpu valid qemu count bad
  while read -r name xlen cpu valid; do
    [ -n "$name" ] || continue
    qemu="$(riscv_qemu "$xlen")"
    if [ -z "$qemu" ]; then
      echo "[sweep:$name] SKIP no qemu-system-riscv$xlen found"; skipped=1; continue
    fi
    count=$(wc -l < "$WORK/$name.txt")
    key="$($EV key --name "sweep against QEMU" --text "$name $xlen $cpu $valid" \
      --file "$WORK/$name.bin" --file "$WORK/$name.txt" --tool "$qemu" \
      --group tools --group host)"
    if seen "$key"; then
      echo "[sweep:$name] $was (skipped: $why)"; continue
    fi
    qemu_disassemble "$qemu" "$WORK/$name.bin" "$count" "$cpu" > "$WORK/$name.qemu"
    if [ "$(wc -l < "$WORK/$name.qemu")" -ne "$count" ]; then
      echo "[sweep:$name] FAIL QEMU printed $(wc -l < "$WORK/$name.qemu") of $count parcels"
      fail=1; continue
    fi
    paste -d'|' "$WORK/$name.txt" "$WORK/$name.qemu" | awk -F'|' '
      {
        mw = substr($1, 1, 4); qw = substr($2, 1, 4)
        m = substr($1, 6); q = substr($2, 6)
        if (mw != qw) { bad++; print "    misaligned: " $0; next }
        if (m == "-") { if (q == "illegal") both++; else refused++; next }
        if (m == q) { agree++; next }
        bad++
        if (bad <= 20) print "    " mw ": Mettle \"" m "\", QEMU \"" q "\""
      }
      END {
        printf "%d %d %d %d\n", agree, both, refused, bad > "/dev/stderr"
      }' > "$WORK/$name.diff" 2> "$WORK/$name.counts"
    read -r agree both refused bad < "$WORK/$name.counts"
    if [ "${bad:-1}" -eq 0 ] && [ "${agree:-0}" -ne "$valid" ]; then
      echo "[sweep:$name] FAIL $agree parcels agree with QEMU, but $valid are valid encodings"
      fail=1
    elif [ "${bad:-1}" -eq 0 ]; then
      line="PASS ($agree parcels print as QEMU prints them on $cpu; $both illegal to both; $refused reserved, HINT or floating-point parcels Mettle refuses)"
      echo "[sweep:$name] $line"
      $EV record "$key" --data "$line" --name "sweep against QEMU" \
        --text "$name $xlen $cpu $valid" --file "$WORK/$name.bin" \
        --file "$WORK/$name.txt" --tool "$qemu" --group tools --group host
      ran_steps=$((ran_steps + 1))
    else
      echo "[sweep:$name] FAIL $bad parcels disagree"; head -20 "$WORK/$name.diff"; fail=1
    fi
  done < "$WORK/sweeps.txt"
}

riscv_qemu() {
  local var="METTLE_RISCV${1}_QEMU" qemu
  qemu="${!var:-}"
  if [ -z "$qemu" ] && command -v "qemu-system-riscv$1" >/dev/null 2>&1; then
    qemu="qemu-system-riscv$1"
  fi
  printf '%s' "$qemu"
}

if [ -s "$WORK/sweeps.txt" ]; then
  run_sweeps
else
  echo "[sweep] FAIL the encoder test wrote no 16-bit sweeps"; fail=1
fi
stamp "QEMU disassembly of the corpus and the 16-bit sweeps"

isa_flag() {
  case "$2" in
    im) printf -- '--isa rv%sim' "$1" ;;
    e) printf -- '--isa rv%semc' "$1" ;;
    f) printf -- '--isa rv%simafc' "$1" ;;
    d) printf -- '--isa rv%simafdc' "$1" ;;
  esac
}

isa_cpu() {
  if [ "$2" = im ]; then
    printf 'rv%si,m=on,zicsr=on,zifencei=on' "$1"
  elif [ "$2" = e ]; then
    printf 'rv%si,e=on,i=off,m=on,c=on,zicsr=on,zifencei=on' "$1"
  elif [ "$2" = f ]; then
    printf 'rv%si,m=on,a=on,f=on,c=on,zicsr=on,zifencei=on' "$1"
  elif [ "$2" = d ]; then
    printf 'rv%si,m=on,a=on,f=on,d=on,c=on,zicsr=on,zifencei=on' "$1"
  else
    printf 'rv%si,m=on,c=on,zicsr=on,zifencei=on' "$1"
  fi
}

run_programs() {
  local dir="$1" name xlen want isa var qemu image expect got
  local passed32=0 passed64=0 missing32=0 missing64=0
  while read -r name xlen want isa; do
    [ -n "$name" ] || continue
    image="$dir/$name.rv$xlen.bin"
    expect="$dir/$name.rv$xlen.expect"
    var="METTLE_RISCV${xlen}_QEMU"
    qemu="${!var:-}"
    if [ -z "$qemu" ] && command -v "qemu-system-riscv$xlen" >/dev/null 2>&1; then
      qemu="qemu-system-riscv$xlen"
    fi
    if [ -z "$qemu" ]; then
      eval "missing$xlen=1"; continue
    fi
    if [ ! -s "$image" ] || [ ! -f "$expect" ]; then
      echo "[run:rv$xlen] FAIL $name: image or expected text missing"; fail=1; continue
    fi
    timeout 60 "$qemu" -M virt -cpu "$(isa_cpu "$xlen" "$([ "$isa" = c ] || echo im)")" \
      -bios none -display none -monitor none -serial stdio \
      -device "loader,file=$image,addr=$BASE,force-raw=on" \
      >"$WORK/run.out" 2>"$WORK/run.err" </dev/null
    got=$?
    if [ "$got" -ne "$want" ]; then
      echo "[run:rv$xlen] FAIL $name: exit $got, expected $want"
      head -c 400 "$WORK/run.out" | sed 's/^/    /'; fail=1; continue
    fi
    if ! cmp -s "$WORK/run.out" "$expect"; then
      echo "[run:rv$xlen] FAIL $name: output differs (< expected, > QEMU)"
      diff "$expect" "$WORK/run.out" | head -12 | sed 's/^/    /'; fail=1; continue
    fi
    eval "passed$xlen=\$((passed$xlen + 1))"
  done < "$dir/manifest.txt"
  for xlen in 32 64; do
    if [ "$(eval "echo \$missing$xlen")" -ne 0 ]; then
      echo "[run:rv$xlen] SKIP no qemu-system-riscv$xlen found"; skipped=1
    else
      echo "[run:rv$xlen] $(eval "echo \$passed$xlen") programs ran correctly on QEMU"
    fi
  done
}

if [ ! -f bin/libmtlc.a ]; then
  echo "[emit] FAIL bin/libmtlc.a is missing (run 'make' first)"; fail=1
else
  emit_cc="$(command -v gcc || command -v clang)"
  if ! "$emit_cc" -std=c99 -Wall -Wextra -Werror -g -O0 -Isrc -Iinclude \
        tests/riscv_emit_test.c bin/libmtlc.a -lm -o "$WORK/riscv_emit_test" \
        2>"$WORK/build.emit.log"; then
    echo "[emit] BUILD FAILED"; sed 's/^/    /' "$WORK/build.emit.log"; fail=1
  else
    mkdir -p "$WORK/programs"
    set -- --name "emit test and its programs" --file "$WORK/riscv_emit_test" \
      --text "$(metenv)" --group emulators --group tools --group host
    key="$($EV key "$@")"
    if seen "$key"; then
      replay
    elif "$WORK/riscv_emit_test" "$WORK/programs" >"$WORK/run.emit.log" 2>&1 &&
       grep -q "RESULT: PASS" "$WORK/run.emit.log" &&
       [ -s "$WORK/programs/manifest.txt" ]; then
      before="$fail"
      {
        echo "[emit] PASS ($(grep -E '^[0-9]+ passed' "$WORK/run.emit.log" | tail -1))"
        run_programs "$WORK/programs"
      } > "$WORK/emit.lines"
      cat "$WORK/emit.lines"
      if [ "$fail" = "$before" ] && ! grep -q 'FAIL\|SKIP' "$WORK/emit.lines"; then
        $EV record "$key" --data "$(cat "$WORK/emit.lines")" "$@"
      fi
      ran_steps=$((ran_steps + 1))
    else
      echo "[emit] FAIL"; tail -30 "$WORK/run.emit.log" | sed 's/^/    /'; fail=1
    fi
  fi
fi
stamp "emit test and its programs on QEMU"

PROGRAM_BASE=0x80100000
STACK_TOP=0x88000000

use_lowering() {
  if [ "${LOWERING:-}" = graph ]; then unset METTLE_RISCV_SKIP; fi
  LOWERING="$1"
  LTAG=":$1"
  unset METTLE_RISCV_CHECK METTLE_RISCV_BASELINE METTLE_RISCV_NO_HOMES
  case "$1" in
    opt) export METTLE_RISCV_CHECK=1 ;;
    graph) export METTLE_RISCV_CHECK=1 METTLE_RISCV_SKIP=classic ;;
    baseline) export METTLE_RISCV_BASELINE=1 ;;
    slots) export METTLE_RISCV_BASELINE=1 METTLE_RISCV_NO_HOMES=1 ;;
  esac
}
use_lowering opt

run_images() {
  local rc
  python3 tools/test-riscv-images.py --work "$WORK" >"$WORK/images.log" 2>&1
  rc=$?
  cat "$WORK/images.log"
  if [ "$rc" -eq 64 ]; then
    skipped=1
  elif [ "$rc" -ne 0 ]; then
    fail=1
  fi
}

if [ -f bin/libmtlc.a ] && [ -x bin/mettle ]; then
  run_images
else
  echo "[fixtures] FAIL bin/mettle or bin/libmtlc.a is missing (run 'make' first)"; fail=1
fi
stamp "fixtures, console, standalone and boards"

run_ir_programs() {
  local dir="$WORK/ir" qemu var cc name xlen want got
  local total=0 agreed=0
  cc="$(command -v gcc || command -v clang)"
  if [ ! -f tests/riscv_ir_test.c ]; then
    return
  fi
  if [ ! -x "$WORK/riscv_ir_test" ] &&
     ! "$cc" -std=c99 -Wall -Wextra -Werror -g -O0 -Isrc -Iinclude \
        tests/riscv_ir_test.c bin/libmtlc.a -lm -o "$WORK/riscv_ir_test" \
        2>"$WORK/build.ir.log"; then
    echo "[ir$LTAG] BUILD FAILED"; sed 's/^/    /' "$WORK/build.ir.log"; fail=1; return
  fi
  set -- --name "ir test and its programs" --file "$WORK/riscv_ir_test" \
    --file "$WORK/shim32.bin" --file "$WORK/shim64.bin" --text "$(metenv)" \
    --group emulators --group tools --group host
  key="$($EV key "$@")"
  if seen "$key"; then
    replay; return
  fi
  ir_record=("$@")
  rm -rf "$dir"; mkdir -p "$dir"
  if ! "$WORK/riscv_ir_test" "$dir" >"$WORK/run.ir.log" 2>&1 ||
     ! grep -q "RESULT: PASS" "$WORK/run.ir.log" || [ ! -s "$dir/manifest.txt" ]; then
    echo "[ir$LTAG] FAIL"; tail -30 "$WORK/run.ir.log" | sed 's/^/    /'; fail=1; return
  fi
  echo "[ir$LTAG] PASS ($(grep -E '^[0-9]+ passed' "$WORK/run.ir.log" | tail -1))"
  while read -r name xlen want; do
    [ -n "$name" ] || continue
    var="METTLE_RISCV${xlen}_QEMU"
    qemu="${!var:-}"
    if [ -z "$qemu" ] && command -v "qemu-system-riscv$xlen" >/dev/null 2>&1; then
      qemu="qemu-system-riscv$xlen"
    fi
    if [ -z "$qemu" ]; then
      echo "[ir$LTAG] SKIP no qemu-system-riscv$xlen found"; skipped=1; return
    fi
    if [ ! -s "$WORK/shim$xlen.bin" ]; then
      echo "[ir$LTAG] FAIL the rv$xlen boot shim is missing"; fail=1; return
    fi
    total=$((total + 1))
    timeout 30 "$qemu" -M virt -cpu "$(isa_cpu "$xlen" "")" \
      -bios none -display none -monitor none -serial stdio \
      -device "loader,file=$WORK/shim$xlen.bin,addr=$BASE,force-raw=on" \
      -device "loader,file=$dir/$name.rv$xlen.bin,addr=$PROGRAM_BASE,force-raw=on" \
      >"$WORK/run.out" 2>"$WORK/run.err" </dev/null
    got=$?
    if [ "$got" -ne "$want" ]; then
      echo "[ir$LTAG] FAIL $name (rv$xlen): returned $got, the model says $want $(head -c 60 "$WORK/run.out" | tr '\n' ' ')"
      fail=1; continue
    fi
    agreed=$((agreed + 1))
  done < "$dir/manifest.txt"
  echo "[ir$LTAG] $agreed of $total programs return what the model computes"
}

if [ -f bin/libmtlc.a ]; then
  for lowering in opt baseline; do
    use_lowering "$lowering"
    before="$fail"
    ir_record=()
    run_ir_programs > "$WORK/ir.lines"
    cat "$WORK/ir.lines"
    if [ "${#ir_record[@]}" -gt 0 ]; then
      ran_steps=$((ran_steps + 1))
      if [ "$fail" = "$before" ] && ! grep -q 'FAIL\|SKIP' "$WORK/ir.lines"; then
        $EV record "$key" --data "$(cat "$WORK/ir.lines")" "${ir_record[@]}"
      fi
    fi
  done
  use_lowering opt
fi
stamp "ir test and its programs on QEMU"

IMAGE_PROGRAMS="tests/riscv/board_hello.mettle tests/riscv/board_globals.mettle \
tests/riscv/board_strings.mettle tests/riscv/board_relocs.mettle"

image_test_build() {
  local cc exe last=""
  for cc in gcc clang; do
    command -v "$cc" >/dev/null 2>&1 || continue
    exe="$WORK/riscv_image_test.$cc"
    if ! "$cc" -std=c99 -Wall -Wextra -Werror -g -O0 -Isrc -Iinclude \
          tests/riscv_image_test.c bin/libmtlc.a -lm -o "$exe" \
          2>"$WORK/build.image.$cc.log"; then
      echo "[image:$cc] BUILD FAILED" >&2
      sed 's/^/    /' "$WORK/build.image.$cc.log" >&2
      fail=1; continue
    fi
    last="$exe"
  done
  printf '%s' "$last"
}

image_run() {
  local tag="$1"; shift
  if "$IMAGE_TEST" "$@" >"$WORK/image.log" 2>&1 &&
     grep -q "RESULT: PASS" "$WORK/image.log"; then
    return 0
  fi
  echo "[image] FAIL $tag"; grep -E '^FAIL' "$WORK/image.log" | head -12 |
    sed 's/^/    /'; fail=1; return 1
}

image_build() {
  local flags="" extra=()
  [ "$4" = release ] && flags="--release"
  [ -n "${6:-}" ] && extra=(--stdlib "$6")
  rm -f "$5"
  bin/mettle $flags "$1" --target "riscv$3-none" "${extra[@]}" --board "$2" \
    --emit-flat "$5" >"$WORK/image.build.log" 2>&1 && [ -s "$5" ]
}

image_overlay() {
  local dir="$WORK/stdlib-overlay" entry
  mkdir -p "$dir/std/board"
  for entry in "$ROOT"/stdlib/std/*; do
    [ "$(basename "$entry")" = board ] || ln -s "$entry" "$dir/std/"
  done
  for entry in "$ROOT"/stdlib/std/board/*; do
    ln -s "$entry" "$dir/std/board/"
  done
  ln -s "$ROOT/tests/riscv/boards/virt_wrapped.mettle" "$dir/std/board/"
  printf '%s' "$dir"
}

run_image_wrapped() {
  local overlay source name xlen mode qemu expect got
  local total=0 agreed=0 out="$WORK/wrapped"
  overlay="$(image_overlay)"
  mkdir -p "$out"
  for source in $IMAGE_PROGRAMS; do
    name="$(basename "$source" .mettle)"
    expect="$(dirname "$source")/$name.expect"
    for xlen in 32 64; do
      qemu="$(riscv_qemu "$xlen")"
      if [ -z "$qemu" ]; then
        echo "[image] SKIP no qemu-system-riscv$xlen found"; skipped=1; continue
      fi
      for mode in debug release; do
        total=$((total + 1))
        if ! image_build "$source" virt-wrapped "$xlen" "$mode" "$out/w.bin" "$overlay" ||
           ! image_build "$source" virt-wrapped "$xlen" "$mode" "$out/w.uf2" "$overlay"; then
          echo "[image] FAIL $name on virt-wrapped rv$xlen ($mode) did not build"
          head -5 "$WORK/image.build.log" | sed 's/^/    /'; fail=1; continue
        fi
        rm -f "$out/unpacked.bin" "$out/code.bin"
        image_run "$name on virt-wrapped rv$xlen ($mode)" wrapped "$xlen" \
          "$out/w.bin" "$out/w.uf2" "$out" || continue
        timeout 60 "$qemu" -M virt -cpu "$(isa_cpu "$xlen" "")" \
          -bios none -display none -monitor none -serial stdio \
          -device "loader,file=$out/code.bin,addr=0x80000000,force-raw=on" \
          -device "loader,file=$out/unpacked.bin,addr=0x84000000,force-raw=on" \
          -device "loader,addr=0x80000010,cpu-num=0" \
          >"$WORK/run.out" 2>"$WORK/run.err" </dev/null
        got=$?
        if [ "$got" -ne 0 ] || ! cmp -s "$WORK/run.out" "$expect"; then
          echo "[image] FAIL $name on virt-wrapped rv$xlen ($mode): status $got, output (< expected, > QEMU)"
          diff "$expect" "$WORK/run.out" | head -8 | sed 's/^/    /'
          fail=1; continue
        fi
        agreed=$((agreed + 1))
      done
    done
  done
  echo "[image] $agreed of $total virt-wrapped images (header, entry and stack words, second mapping, UF2) unpack, boot on QEMU and print what is expected"
}

if [ -x bin/mettle ] && [ -f bin/libmtlc.a ] && [ -f tests/riscv_image_test.c ]; then
  IMAGE_TEST="$(image_test_build)"
  if [ -z "$IMAGE_TEST" ]; then
    echo "[image] FAIL no host C compiler built tests/riscv_image_test.c"; fail=1
  else
    echo "[image] host test built with $(ls "$WORK"/riscv_image_test.* | sed 's/.*\.//' | tr '\n' ' ')"
    run_image_wrapped
  fi
fi
stamp "board images"

run_linux() {
  local rc
  (unset METTLE_RISCV_CHECK METTLE_RISCV_BASELINE METTLE_RISCV_NO_HOMES
   world linux bash tools/test-riscv-linux.sh) >"$WORK/linux.log" 2>&1
  rc=$?
  sed 's/^/  /' "$WORK/linux.log"
  if [ "$rc" -eq 64 ]; then
    echo "[linux] not run: no user-mode emulator (qemu-riscv64, qemu-riscv32) for the programs; the structure checks above passed"
  elif [ "$rc" -ne 0 ]; then
    echo "[linux] FAIL"; fail=1
  else
    skipnote "$WORK/linux.log"
    echo "[linux] PASS$NOTE"
  fi
}

if [ -x bin/mettle ] && [ -f tools/test-riscv-linux.sh ]; then
  run_linux
fi
stamp "Linux targets"

run_shared() {
  local rc
  (unset METTLE_RISCV_CHECK METTLE_RISCV_BASELINE METTLE_RISCV_NO_HOMES
   python3 tools/test-riscv-shared.py) >"$WORK/shared.log" 2>&1
  rc=$?
  sed 's/^/  /' "$WORK/shared.log"
  if [ "$rc" -ne 0 ]; then
    echo "[shared] FAIL"; fail=1
  else
    echo "[shared] PASS"
  fi
}

if [ -x bin/mettle ] && [ -f tools/test-riscv-shared.py ]; then
  run_shared
fi
stamp "shared libraries"

echo "evidence: ran $ran_steps, skipped $skipped_steps"

if [ "$fail" -ne 0 ]; then
  exit 1
fi
if [ "$skipped" -ne 0 ]; then
  exit 64
fi
exit 0
