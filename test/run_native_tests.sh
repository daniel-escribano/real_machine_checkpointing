#!/bin/bash
# run_native_tests.sh - Regression tests of the checkpoint/restore flow that
# run on the host (build/loader_pie), without gem5.
#
#   test/run_native_tests.sh [N]      # N = repetitions of the random tests (default 10)
#
# Checkpoints are generated with launch_scripts/gen_ckpt.sh, the same single
# path used for SPEC and for the gem5 end-to-end test (launch_scripts/e2e_altek.sh).
#
# Each test targets a bug that used to break the flow:
#   target_app  PIE app with ckpt_dump(): fpregs_size/rax restored
#   test_fd     FD restore, remapping OLD=NEW, sinkholed writes
#   redzone     loader must not write below the restored %rsp (red zone)
#   malloc      dump from a signal that lands inside malloc (no deadlock),
#               and restored malloc keeps working (program break moved)
#   threads     programs with several threads (pthreads, OpenMP) dumped at random
#               points: all the threads are captured and recreated
#   at_addr     CKPT_AT_ADDR: exact count and emulation of the hooked instruction
#   insts2addr  trigger after N instructions without perf (needs DYNAMORIO_HOME)
#   vdso        clock_gettime/gettimeofday keep working after restore
#
# What these CANNOT check (gem5-only behaviour) is covered by
# launch_scripts/e2e_altek.sh and docs/VERIFICACION_GEM5.md.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(dirname "$HERE")"
GEN="$REPO/launch_scripts/gen_ckpt.sh"
N="${1:-10}"

make -C "$REPO" >/dev/null || { echo "build failed"; exit 1; }
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"
CFL="-O2 -mno-avx -mno-avx2"
gcc $CFL -fPIE -pie -o test_redzone       "$HERE/test_redzone.c"
gcc $CFL -fPIE -pie -o test_signal_malloc "$HERE/test_signal_malloc.c"
gcc -O1 -mno-avx -fPIE -pie -o test_vdso  "$HERE/test_vdso.c"
gcc -O1 -mno-avx -fPIE -pie -o test_insts "$HERE/test_insts.c"
gcc $CFL -fPIE -pie -pthread -o test_threads   "$HERE/test_threads.c"
gcc $CFL -fPIE -pie -fopenmp -o test_omp       "$HERE/test_omp.c"
gcc -O1 -mno-avx -fPIE -pie -pthread -o test_emul "$HERE/test_emul.c"
gcc -O1 -mno-avx -fPIE -pie -o test_count      "$HERE/test_count.c"
gcc -O1 -mno-avx -fPIE -pie -rdynamic -o test_pthread_stub "$HERE/test_pthread_stub.c"
# target_app y test_fd llaman a ckpt_dump() (src/dumper.c + dumper_asm.S enlazados dentro del PIE)
gcc $CFL -fPIE -pie -fno-stack-protector -fno-builtin -o target_app \
    "$HERE/target_app.c" "$REPO/src/dumper.c" "$REPO/src/dumper_asm.S"

pass=0; fail=0
ok()  { echo "  PASS  $*"; pass=$((pass+1)); }
ko()  { echo "  FAIL  $*"; fail=$((fail+1)); }

gen() { "$GEN" "$@" > /dev/null 2> gen.err || { cat gen.err; return 1; }; }
restore() {    # restore <loader> <ckpt> [args]: program stdout
    local ld=$1 ck=$2; shift 2
    timeout 60 setarch -R "$REPO/build/$ld" "$ck" "$@" 2> "$ck.restore.log"
}

# ms that a program takes on this machine: the dump must fall before it ends
# (minimum of 3: with the machine busy one alone may be too long)
duration() {
    local i t0
    for i in 1 2 3; do t0=$(date +%s%N); "$@" > /dev/null; echo $(( ($(date +%s%N) - t0) / 1000000 )); done | sort -n | head -1
}

echo "=== size of libckpt.so in memory ==="
# It is the first library mapped: one page more or less moves all the others,
# so the new checkpoints would not match the SPEC ones already generated.
libckpt_size=$(readelf -lW "$REPO/build/libckpt.so" | awk '$1 == "LOAD" {print $3, $6}' | tail -1 | { read -r v m; echo $(( (v + m + 4095) / 4096 )); })
readelf -lW "$REPO/build/libckpt.so" | grep -q ' TLS ' && ko "libckpt.so has TLS variables (they shift those of libc)" || ok "libckpt.so has no TLS"
[ "$libckpt_size" = 182 ] && ok "libckpt.so takes 182 pages" || ko "libckpt.so takes $libckpt_size pages, not 182 (adjust MAPS_BUF_SZ)"

echo "=== target_app (PIE, ckpt_dump) ==="
gen -w -o t.ckpt -- ./target_app "$WORK/t.ckpt"
ref=$(grep -o 'checksum=0x[0-9a-f]*' t.ckpt.log | tail -1)
grep -q "fpregs_size = 512" t.ckpt.inspect && ok "fpregs_size saved" || ko "fpregs_size not 512"
restore loader_pie t.ckpt > /dev/null
got=$(grep -o 'checksum=0x[0-9a-f]*' t.ckpt.restore.log)
[ -n "$ref" ] && [ "$ref" = "$got" ] && ok "restored checksum matches ($ref)" || ko "checksum '$got' != '$ref'"

echo "=== test_fd ==="
"$HERE/run_test.sh" > fd.log 2>&1 && ok "test_fd" || { ko "test_fd"; tail -5 fd.log; }

echo "=== red zone ($N runs) ==="
dur=$(duration ./test_redzone)
for i in $(seq 1 "$N"); do
    gen -t $(( dur * 1000 * (100 + 350 * i / N) )) -o rz.ckpt -- ./test_redzone || { ko "redzone run $i: no checkpoint"; continue; }
    out=$(restore loader_pie rz.ckpt)
    if [[ "$out" == *"REDZONE OK"* && "$out" != *CORRUPT* ]]; then ok "redzone run $i"
    else ko "redzone run $i: '$(echo "$out" | tail -1)'"; fi
done

echo "=== signal inside malloc ($N runs) ==="
dur=$(duration ./test_signal_malloc)
for i in $(seq 1 "$N"); do
    # gen_ckpt fails (timeout) if the dump deadlocks inside malloc
    gen --timeout 20 -t $(( (RANDOM % (dur * 35 / 100) + dur / 10) * 1000000 )) -o m.ckpt -- ./test_signal_malloc \
        || { ko "malloc run $i: no checkpoint (deadlock?)"; continue; }
    out=$(restore loader_pie m.ckpt)
    [[ "$out" == *"MALLOC OK"* ]] && ok "malloc run $i" || ko "malloc run $i: '$(echo "$out" | tail -1)'"
done

echo "=== several threads ($N runs of each) ==="
export OMP_NUM_THREADS=4
threads_run() {    # threads_run <name> <threads (regex)> <expected text> <command...>
    local name=$1 nthr=$2 want=$3 i ms out dur; shift 3
    dur=$(duration "$@")
    for i in $(seq 1 "$N"); do
        ms=$(( RANDOM % (dur * 35 / 100) + dur / 10 ))
        gen --timeout 20 -t ${ms}000000 -o th.ckpt -- "$@" || { ko "$name run $i ($ms ms): no checkpoint"; continue; }
        grep -q "^--- HILOS ($nthr) ---" th.ckpt.inspect || { ko "$name run $i ($ms ms): not $nthr threads"; continue; }
        out=$(restore loader_pie th.ckpt)
        [[ "$out" == *"$want"* ]] && ok "$name run $i ($ms ms)" || ko "$name run $i ($ms ms): '$(echo "$out" | tail -1)'"
    done
}
threads_run sync 4 "FIN fallos=0" ./test_threads sync 4 1000000
# join creates and joins its threads in rounds: between two there are fewer
threads_run join "[234]" "FIN fallos=0" ./test_threads join 4 100000000
threads_run mp   4 "FIN fallos=0" ./test_threads mp 4 20000000
threads_run omp  4 "$(./test_omp 400)" ./test_omp 400

echo "=== dump at an address (no perf), hooked instruction emulated ==="
offset() { nm "$1" | awk -v s="$2" '$3 == s {sub(/^0+/, "", $1); print "0x" $1}'; }
for l in e_nop e_push e_push12 e_call e_jz e_jg32 e_jmp e_ret e_jnz; do
    o=$(offset test_emul $l)
    # -w: the program goes on after the dump, so its own result is checked too
    gen -w --timeout 20 -a "+$o:55555" -o e.ckpt -- ./test_emul || { ko "at_addr $l: no checkpoint"; continue; }
    out=$(restore loader_pie e.ckpt)
    [[ "$(cat e.ckpt.stdout)" == *"EMUL OK"* && "$out" == *"EMUL OK"* ]] && ok "at_addr $l" || ko "at_addr $l: '$(tail -1 e.ckpt.stdout)' / '$out'"
done
o=$(offset test_emul e_nop)
gen --timeout 20 -a "+$o:80000" -o e.ckpt -- ./test_emul && ok "at_addr: last execution (80000)" || ko "at_addr: 80000 does not fire"
"$GEN" -a "+$o:80001" -o e.ckpt -- ./test_emul > /dev/null 2>&1 && ko "at_addr: 80001 fires" || ok "at_addr: 80001 does not fire"

echo "=== trigger after N instructions without perf (insts2addr) ==="
if [ -x "${DYNAMORIO_HOME:-}/bin64/drrun" ]; then
    # test_count runs 600000 instructions per iteration
    a=$("$REPO/tools/insts2addr/insts2addr.sh" -n 1000000000 -- ./test_count 2> i2a.err); it=${a##*:}
    [ -n "$a" ] && [ "$it" -ge 1665 ] && [ "$it" -le 1668 ] && ok "insts2addr count ($a)" || ko "insts2addr count: '$a' $(tail -1 i2a.err)"
    gen -a "$a" -o c.ckpt -- ./test_count && out=$(restore loader_pie c.ckpt)
    [[ "$out" == *"FINAL 800000000"* ]] && ok "insts2addr restored" || ko "insts2addr restore: '$out'"
else
    echo "  SKIP  DYNAMORIO_HOME not set"
fi

echo "=== vdso ==="
gen -t 300000000 -o v.ckpt -- ./test_vdso || ko "vdso: no checkpoint"
out=$(restore loader_pie v.ckpt)
[[ "$out" == *"CLOCK OK"* ]] && ok "vdso clock" || ko "vdso clock: '$(echo "$out" | tail -1)'"

echo "=== pthread_create fails (POSIX timer, no timer thread) ==="
# test_pthread_stub redefine pthread_create para que devuelva siempre EAGAIN
# (se exporta con -rdynamic). Si libckpt armara el temporizador con un hilo, no
# se crearia y no habria .ckpt. Con timer_create no usa pthread_create, asi que
# el checkpoint si debe generarse y restaurarse.
if gen -t 1000000000 -o pthread.ckpt -- ./test_pthread_stub; then
    out=$(restore loader_pie pthread.ckpt)
    [[ "$out" == *"STUB DONE"* ]] && ok "timer without pthread_create" || ko "timer without pthread_create: '$(echo "$out" | tail -1)'"
else
    ko "timer sin pthread_create: no checkpoint (no se armo el temporizador?)"
fi

echo "=== trigger after N instructions ==="
if [ "$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo 9)" -gt 2 ] && [ "$(id -u)" != 0 ]; then
    echo "  SKIP  perf_event_paranoid > 2"
else
    for n in 500000000 3000000000; do
        if gen -n "$n" -o i.ckpt -- ./test_insts; then
            c=$(sed -n 's/.*Instructions at dump: \([0-9]*\).*/\1/p' i.ckpt.log)
            [ -n "$c" ] && [ "$c" -ge "$n" ] && [ "$c" -lt $((n + 1000000)) ] \
                && ok "dump at $c instructions (requested $n)" || ko "dump at '$c' instructions (requested $n)"
            out=$(restore loader_pie i.ckpt)
            [[ "$out" == *"INSTS OK"* ]] && ok "restored after $n instructions" || ko "restore after $n: '$(echo "$out" | tail -1)'"
        else
            ko "no checkpoint after $n instructions"
        fi
    done
fi

echo "=== restored program exit code ==="
restore loader_pie t.ckpt > /dev/null; rc=$?
[ "$rc" = 0 ] && ok "restored target_app exits with 0" || ko "restored target_app exit code $rc"

echo ""
echo "RESULT: $pass passed, $fail failed"
[ $fail -eq 0 ]
