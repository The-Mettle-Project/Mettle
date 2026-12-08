#!/usr/bin/env bash
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$ROOT" || exit 2

METTLE="$ROOT/bin/mettle"
JOBS="$(python3 "$ROOT/tools/fuzz/evidence.py" jobs)"
fail=0
skipped=0

export METTLE_RISCV_LINUX_ENV="set by the runner = yes"
unset METTLE_RISCV_LINUX_UNSET METTLE_RISCV_LINUX_EN

if [ ! -x "$METTLE" ] || [ ! -f bin/libmtlc.a ]; then
  echo "[linux] FAIL bin/mettle or bin/libmtlc.a is missing (run 'make' first)"
  exit 1
fi

user_qemu() {
  local var="METTLE_RISCV${1}_USER_QEMU" qemu
  qemu="${!var:-}"
  if [ -z "$qemu" ] && [ -x "$HOME/.local/opt/qemu-user/bin/qemu-riscv$1" ]; then
    qemu="$HOME/.local/opt/qemu-user/bin/qemu-riscv$1"
  fi
  if [ -z "$qemu" ] && command -v "qemu-riscv$1" >/dev/null 2>&1; then
    qemu="$(command -v "qemu-riscv$1")"
  fi
  printf '%s' "$qemu"
}

linux_widths() {
  local xlen
  for xlen in 64 32; do
    if "$METTLE" --help 2>&1 | grep -q "riscv$xlen-linux"; then
      printf '%s ' "$xlen"
    fi
  done
}

use_lowering() {
  LOWERING="$1"
  unset METTLE_RISCV_CHECK METTLE_RISCV_BASELINE METTLE_RISCV_NO_HOMES
  case "$1" in
    opt) export METTLE_RISCV_CHECK=1 ;;
    baseline) export METTLE_RISCV_BASELINE=1 ;;
  esac
}
use_lowering opt

isa_flag() {
  [ "$2" = im ] && printf -- '--isa rv%sima' "$1"
}

isa_cpu() {
  if [ "$2" = im ]; then
    printf 'rv%si,m=on,a=on,zicsr=on,zifencei=on' "$1"
  else
    printf 'rv%si,m=on,a=on,c=on,zicsr=on,zifencei=on' "$1"
  fi
}

check_fenv_refusal() {
  local tag="linux:rv$1:fenv"
  if "$METTLE" --build tests/riscv/linux/far/fenv_far.mettle \
       -I tests/riscv/linux --target "riscv$1-linux" -o "$WORK/refused" \
       >"$WORK/riscv.log" 2>&1; then
    echo "[$tag] FAIL built with std/fenv in a module the main file's folder does not hold; it has to be refused"
    fail=1
  elif ! grep -q 'import "std/fenv" in the main file' "$WORK/riscv.log"; then
    echo "[$tag] FAIL the refusal does not say to import std/fenv in the main file:"
    head -3 "$WORK/riscv.log" | sed 's/^/    /'
    fail=1
  else
    echo "[$tag] PASS refused with the import to add"
  fi
}

check_atomic_refusal() {
  local tag="linux:rv$1:atomics"
  if "$METTLE" --build tests/riscv/atomics.mettle --target "riscv$1-linux"        --isa "rv$1imc" -o "$WORK/refused" >"$WORK/riscv.log" 2>&1; then
    echo "[$tag] FAIL built without A; it has to be refused"
    fail=1
  elif ! grep -q "half of A" "$WORK/riscv.log"; then
    echo "[$tag] FAIL the refusal does not name the A extension:"
    head -3 "$WORK/riscv.log" | sed 's/^/    /'
    fail=1
  else
    echo "[$tag] PASS refused without A"
  fi
}

check_run_time_refusals() {
  local flag source tag
  for flag in deadlines tasks; do
    tag="linux:rv$1:check-$flag"
    source=tests/test_deadline_checked.mettle
    [ "$flag" = tasks ] && source=tests/test_task_ok.mettle
    if "$METTLE" --build --no-verify "--check-$flag" "$source" \
         --target "riscv$1-linux" -o "$WORK/refused" >"$WORK/riscv.log" 2>&1; then
      echo "[$tag] FAIL built with --check-$flag; it has to be refused"
      fail=1
    elif ! grep -q -- "--check-$flag does not apply to riscv$1-linux" "$WORK/riscv.log"; then
      echo "[$tag] FAIL the refusal does not name --check-$flag:"
      head -3 "$WORK/riscv.log" | sed 's/^/    /'
      fail=1
    else
      echo "[$tag] PASS refused"
    fi
  done
}

check_machine_rule_refusal() {
  local tag="linux:rv$1:machine-rule"
  if "$METTLE" --build --no-verify -O tests/test_rule_machine_fail.mettle \
       --target "riscv$1-linux" -o "$WORK/refused" >"$WORK/riscv.log" 2>&1; then
    echo "[$tag] FAIL built with a rule over the Machine that never ran"
    fail=1
  elif ! grep -q "a rule over the Machine cannot be checked on riscv$1-linux" "$WORK/riscv.log"; then
    echo "[$tag] FAIL the refusal does not say the rule cannot be checked:"
    head -3 "$WORK/riscv.log" | sed 's/^/    /'
    fail=1
  else
    echo "[$tag] PASS refused"
  fi
}

check_undefined_lines() {
  local tag="linux:rv$1:undefined"
  if "$METTLE" --build --no-verify tests/riscv/linux/undefined_three.mettle \
       --target "riscv$1-linux" -o "$WORK/refused" >"$WORK/riscv.log" 2>&1; then
    echo "[$tag] FAIL linked with three names nothing defines"
    fail=1
  elif [ "$(grep -c 'is not defined by any object' "$WORK/riscv.log")" != 3 ]; then
    echo "[$tag] FAIL the three undefined names are not on three lines:"
    head -4 "$WORK/riscv.log" | sed 's/^/    /'
    fail=1
  else
    echo "[$tag] PASS three undefined names on three lines"
  fi
}

check_board_test_runs() {
  local tag="linux:rv$1:board-test"
  "$METTLE" test --no-verify tests/comptime_tests_demo.mettle \
    --target "riscv$1-none" >"$WORK/riscv.log" 2>&1
  if grep -q '^2 passed, 1 failed, 1 leak' "$WORK/riscv.log"; then
    echo "[$tag] PASS mettle test runs for riscv$1-none"
  else
    echo "[$tag] FAIL mettle test did not run for riscv$1-none:"
    tail -3 "$WORK/riscv.log" | sed 's/^/    /'
    fail=1
  fi
}

mode_flag() {
  [ "$1" = release ] && printf -- '--release'
}

fault_flag() {
  grep -qxF "$1" tests/riscv_faults.txt && printf -- '--allow-faults'
}

STRUCTURE_TEST=""
build_structure_test() {
  local cc exe built=""
  for cc in gcc clang; do
    command -v "$cc" >/dev/null 2>&1 || continue
    exe="$WORK/riscv_linux_test.$cc"
    if ! "$cc" -std=c99 -Wall -Wextra -Werror -g -O0 -Isrc -Iinclude \
          tests/riscv_linux_test.c bin/libmtlc.a -lm -o "$exe" \
          2>"$WORK/build.$cc.log"; then
      echo "[structure:$cc] BUILD FAILED"; sed 's/^/    /' "$WORK/build.$cc.log"
      fail=1; continue
    fi
    built="$built $exe"
  done
  STRUCTURE_TEST="$built"
}

structure_run() {
  local tag="$1" mode="$2" xlen="$3" exe ok=1
  shift 3
  for exe in $STRUCTURE_TEST; do
    if ! "$exe" "$mode" "$xlen" "$@" >"$WORK/structure.log" 2>&1 ||
       ! grep -q "RESULT: PASS" "$WORK/structure.log"; then
      echo "[$tag] FAIL $mode (${exe##*.})"
      grep -v '^RESULT' "$WORK/structure.log" | head -12 | sed 's/^/    /'
      fail=1; ok=0
    fi
  done
  [ "$ok" -eq 1 ] && STRUCTURE_NOTE="$(grep -E '^[0-9]+ passed' "$WORK/structure.log" | tail -1)"
  return $((1 - ok))
}

run_structure() {
  local xlen="$1" tag="structure:rv$1" dir="$WORK/structure$1" mode isa ok=1
  local objects="" executables="" checks=""
  mkdir -p "$dir"
  for mode in debug release; do
    for isa in "" im; do
      local stem="$dir/$mode${isa:+_$isa}"
      if ! "$METTLE" $(mode_flag "$mode") $(isa_flag "$xlen" "$isa") \
            tests/riscv/linux/modules_shapes.mettle \
            --target "riscv$xlen-linux" -o "${stem}_shapes.o" \
            >"$WORK/structure.build.log" 2>&1 ||
         ! "$METTLE" --build --emit-obj $(mode_flag "$mode") $(isa_flag "$xlen" "$isa") \
            tests/riscv/linux/multi_main.mettle --target "riscv$xlen-linux" \
            --link-arg "${stem}_shapes.o" -o "${stem}_multi" \
            >>"$WORK/structure.build.log" 2>&1 ||
         ! "$METTLE" --build --emit-obj $(mode_flag "$mode") $(isa_flag "$xlen" "$isa") \
            tests/riscv/linux/image_data.mettle --target "riscv$xlen-linux" \
            -o "${stem}_data" >>"$WORK/structure.build.log" 2>&1; then
        echo "[$tag] FAIL the programs did not build ($mode${isa:+, $isa})"
        grep -m3 -i error "$WORK/structure.build.log" | sed 's/^/    /'
        fail=1; return
      fi
      objects="$objects ${stem}_shapes.o ${stem}_multi.o ${stem}_data.o"
      executables="$executables ${stem}_multi ${stem}_data"
      mkdir -p "${stem}_link"
      structure_run "$tag" link "$xlen" "${stem}_link" "${stem}_shapes.o" \
        "${stem}_multi.o" || ok=0
      checks="$checks $(sed -n 's/^link: \([0-9]*\) relocations.*/\1/p' "$WORK/structure.log")"
    done
  done
  if ! "$METTLE" --build -g tests/riscv/linux/image_data.mettle \
        --target "riscv$xlen-linux" -o "$dir/symbols_data" \
        >"$WORK/structure.build.log" 2>&1; then
    echo "[$tag] FAIL the program did not build with -g"
    grep -m3 -i error "$WORK/structure.build.log" | sed 's/^/    /'
    fail=1; return
  fi
  executables="$executables $dir/symbols_data"
  structure_run "$tag" object "$xlen" $objects || ok=0
  structure_run "$tag" executable "$xlen" $executables || ok=0
  if [ "$ok" -eq 1 ]; then
    echo "[$tag] PASS 12 objects and 9 executables are well-formed; 4 links recomputed ($(echo $checks | tr ' ' '+') relocations) and their refusals checked"
  fi
}

native_result() {
  local source="$1" mode="$2" args="$3" input="$4" key dir
  local -a argv=()
  key="$(printf '%s|%s|%s' "$source" "$mode" "$args" | md5sum | cut -c1-16)"
  dir="$WORK/native/$key"
  NATIVE_OUT="$dir/stdout"
  if [ ! -f "$dir/status" ]; then
    mkdir -p "$dir/run"
    if ! (unset METTLE_RISCV_CHECK METTLE_RISCV_BASELINE
          "$METTLE" --build --no-verify $(mode_flag "$mode") \
            $(fault_flag "$source") "$source" -o "$dir/run/prog" \
            >"$dir/build.log" 2>&1); then
      echo "build failed" >"$dir/status"
    else
      [ -n "$args" ] && IFS='|' read -ra argv <<<"$args"
      (cd "$dir/run" && timeout 60 ./prog "${argv[@]}" \
          >"$NATIVE_OUT" 2>/dev/null <"$input")
      echo $? >"$dir/status"
    fi
  fi
  NATIVE_STATUS="$(cat "$dir/status")"
  [ "$NATIVE_STATUS" != "build failed" ]
}

compare_run() {
  local tag="$1" label="$2" xlen="$3" isa="$4" exe="$5" args="$6" input="$7"
  local at="${RUNDIR:-$WORK}" got
  local dir="$at/run"
  local -a argv=()
  rm -rf "$dir"; mkdir -p "$dir"
  cp "$exe" "$dir/prog"
  [ -n "$args" ] && IFS='|' read -ra argv <<<"$args"
  (cd "$dir" && timeout 120 "$QEMU" -cpu "$(isa_cpu "$xlen" "$isa")" ./prog \
      "${argv[@]}" >"$at/rv.out" 2>"$at/rv.err" <"$input")
  got=$?
  if [ "$got" -ne "$NATIVE_STATUS" ]; then
    echo "[$tag] FAIL $label: exit status $got, expected $NATIVE_STATUS $(head -c 80 "$at/rv.err" | tr '\n' ' ')"
    fail=1; return 1
  fi
  if ! cmp -s "$at/rv.out" "$NATIVE_OUT"; then
    echo "[$tag] FAIL $label: standard output differs (< expected, > RISC-V)"
    diff "$NATIVE_OUT" "$at/rv.out" | head -6 | sed 's/^/    /'
    fail=1; return 1
  fi
  return 0
}

fixture_job() {
  local tag="$1" xlen="$2" isa="$3" source="$5" mode="$6" name quiet=""
  local RUNDIR="$WORK/jobs/$4"
  name="$(basename "$source" .mettle)"
  if [ "${7:-}" = noverify ]; then
    quiet=--no-verify
  fi
  mkdir -p "$RUNDIR"
  {
    if ! native_result "$source" "$mode" "" /dev/null; then
      echo "[$tag] FAIL $name ($mode): the native build failed"; return
    fi
    if ! "$METTLE" --build $(mode_flag "$mode") $quiet $(fault_flag "$source") "$source" \
          --target "riscv$xlen-linux" $(isa_flag "$xlen" "$isa") \
          -o "$RUNDIR/fixture" >"$RUNDIR/riscv.log" 2>&1; then
      echo "[$tag] FAIL $name ($mode): $(grep -m1 -E 'rror' "$RUNDIR/riscv.log" || echo 'no executable written')"
      return
    fi
    compare_run "$tag" "$name ($mode)" "$xlen" "$isa" "$RUNDIR/fixture" "" \
      /dev/null && echo pass > "$RUNDIR/passed"
  } > "$RUNDIR/out" 2>&1
}

run_fixtures() {
  local xlen="$1" isa="${2:-}" source verify mode i=0 n
  local total=0 agreed=0 tag="linux:rv$1:$LOWERING${2:+:$2}"
  rm -rf "$WORK/jobs"; mkdir -p "$WORK/jobs"
  : > "$WORK/jobs.list"
  while read -r source verify; do
    case "$source" in ''|'#'*) continue ;; esac
    for mode in debug release; do
      printf '%s %s %s%s\n' "$i" "$source" "$mode" "${verify:+ $verify}" \
        >> "$WORK/jobs.list"
      i=$((i + 1))
    done
  done < tests/riscv_fixtures.txt
  export WORK METTLE QEMU
  export -f fixture_job native_result compare_run mode_flag fault_flag isa_flag isa_cpu
  xargs -P "$JOBS" -L1 bash -c 'fixture_job "$@"' _ "$tag" "$xlen" "$isa" \
    < "$WORK/jobs.list"
  n="$(wc -l < "$WORK/jobs.list")"
  for ((i = 0; i < n; i++)); do
    total=$((total + 1))
    cat "$WORK/jobs/$i/out" 2>/dev/null ||
      echo "[$tag] FAIL $(sed -n "$((i + 1))p" "$WORK/jobs.list"): the run did not start"
    if [ -f "$WORK/jobs/$i/passed" ]; then
      agreed=$((agreed + 1))
    else
      fail=1
    fi
  done
  echo "[$tag] $agreed of $total runs print and exit as x86-64 does"
}

build_hosted() {
  local kind="$1" xlen="$2" mode="$3" main="$4" part="$5"
  local n=0 objects=() one
  rm -f "$WORK/hosted" "$WORK"/hosted.part*.o
  if [ "$kind" = link ]; then
    : >"$WORK/riscv.log"
    for one in ${part//,/ }; do
      n=$((n + 1))
      "$METTLE" $(mode_flag "$mode") "$one" --target "riscv$xlen-linux" \
        -o "$WORK/hosted.part$n.o" >>"$WORK/riscv.log" 2>&1 || return 1
      objects+=(--link-arg "$WORK/hosted.part$n.o")
    done
    "$METTLE" --build $(mode_flag "$mode") "$main" \
      --target "riscv$xlen-linux" "${objects[@]}" \
      -o "$WORK/hosted" >>"$WORK/riscv.log" 2>&1
    return
  fi
  "$METTLE" --build $(mode_flag "$mode") $(fault_flag "$main") "$main" \
    --target "riscv$xlen-linux" -o "$WORK/hosted" >"$WORK/riscv.log" 2>&1
}

run_hosted() {
  local xlen="$1" kind source part oracle widths modes args mode input name
  local total=0 agreed=0 tag="hosted:rv$1:$LOWERING"
  local status expected
  while read -r kind source rest; do
    case "$kind" in ''|'#'*) continue ;; esac
    part=""; oracle="$source"; status=""; expected=""
    if [ "$kind" = link ]; then
      read -r part oracle widths modes args <<<"$rest"
    elif [ "$kind" = expect ]; then
      read -r widths modes status expected args <<<"$rest"
    else
      read -r widths modes args <<<"$rest"
    fi
    [ "$widths" = both ] || [ "$widths" = "$xlen" ] || continue
    name="$(basename "$source" .mettle)${args:+ [$args]}"
    input="${source%.mettle}.stdin"
    [ -f "$input" ] || input=/dev/null
    for mode in debug release; do
      [ "$modes" = both ] || [ "$modes" = "$mode" ] || continue
      total=$((total + 1))
      if [ "$kind" = expect ]; then
        NATIVE_STATUS="$status"; NATIVE_OUT="$expected"
      elif ! native_result "$oracle" "$mode" "$args" "$input"; then
        echo "[$tag] FAIL $name ($mode): the native build of $oracle failed"
        fail=1; continue
      fi
      if ! build_hosted "$kind" "$xlen" "$mode" "$source" "$part"; then
        echo "[$tag] FAIL $name ($mode): $(grep -m1 -E 'rror' "$WORK/riscv.log" || echo 'no executable written')"
        fail=1; continue
      fi
      compare_run "$tag" "$name ($mode)" "$xlen" "" "$WORK/hosted" "$args" \
        "$input" && agreed=$((agreed + 1))
    done
  done < tests/riscv_linux.txt
  echo "[$tag] $agreed of $total runs print and exit as x86-64 does (or, for the expect lines, as written down)"
}

build_structure_test
if [ -z "$STRUCTURE_TEST" ]; then
  echo "[structure] FAIL no host C compiler built tests/riscv_linux_test.c"
  exit 1
fi
echo "[structure] host test built with$(for exe in $STRUCTURE_TEST; do printf ' %s' "${exe##*.}"; done)"

for width in $(linux_widths); do
  run_structure "$width"
  check_atomic_refusal "$width"
  check_fenv_refusal "$width"
  check_run_time_refusals "$width"
  check_machine_rule_refusal "$width"
  check_undefined_lines "$width"
  check_board_test_runs "$width"
done

for width in $(linux_widths); do
  QEMU="$(user_qemu "$width")"
  if [ -z "$QEMU" ]; then
    echo "[linux:rv$width] SKIP no qemu-riscv$width found (set METTLE_RISCV${width}_USER_QEMU)"
    skipped=1; continue
  fi
  if [ "$(uname -m)" != "x86_64" ]; then
    echo "[linux:rv$width] SKIP the x86-64 oracle needs an x86-64 host"
    skipped=1; continue
  fi
  for lowering in opt baseline; do
    [ "$lowering" = opt ] || [ -z "${METTLE_RISCV_LINUX_QUICK:-}" ] || continue
    use_lowering "$lowering"
    run_fixtures "$width"
    run_hosted "$width"
  done
  use_lowering opt
  [ -n "${METTLE_RISCV_LINUX_QUICK:-}" ] || run_fixtures "$width" im
done

if [ "$fail" -ne 0 ]; then
  exit 1
fi
if [ "$skipped" -ne 0 ]; then
  exit 64
fi
exit 0
