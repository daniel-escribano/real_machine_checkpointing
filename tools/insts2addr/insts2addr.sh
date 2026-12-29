#!/bin/bash
# insts2addr.sh - Punto de volcado para "tras N instrucciones" sin perf ni sudo.
#
# Uso:
#   insts2addr.sh -n INSTR [-C DIR] [-i FICHERO] [--max-hits H] [--max-drift D] [--dry-run] -- comando [args...]
#
#   Escribe en stdout [OBJ]+0xDESPL:N, el argumento de gen_ckpt.sh -a:
#     A=$(tools/insts2addr/insts2addr.sh -n 5000000000 -- ./prog args) && launch_scripts/gen_ckpt.sh -a "$A" -o x.ckpt -- ./prog args
#
#   -n INSTR       instrucciones de usuario desde el arranque, sumando todos los hilos (cuenta tambien el enlazador dinamico, ~0,1 M)
#   -C, -i         como en gen_ckpt.sh (directorio de trabajo y entrada estandar)
#   --max-hits H   veces que puede haberse ejecutado el punto (por defecto 1000000): cada una cuesta una senal al volcar
#   --max-drift D  instrucciones de mas que se aceptan para encontrarlo (por defecto, el menor de INSTR y 1e9)
#
# Ejecuta el programa bajo DynamoRIO (cuenta por software, sin permisos), mas lento que en nativo, hasta el punto elegido. Hay que usar la misma
# maquina, entrada y numero de hilos que en el volcado. Con hilos, el reparto del trabajo cambia de una ejecucion a otra y el numero es aproximado.
# DYNAMORIO_HOME: carpeta de DynamoRIO (paquete DynamoRIO-Linux de github.com/DynamoRIO/dynamorio/releases, no se instala).
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../../launch_scripts/_common.sh"
LOG_COMPONENT=insts2addr
AQUI="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
N=""; DIR="$PWD"; STDIN=/dev/null; HITS=1000000; DRIFT=""; DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        -n) N=$2; shift 2 ;;
        -C) DIR=$2; shift 2 ;;
        -i) STDIN=$(realpath -e "$2"); shift 2 ;;
        --max-hits) HITS=$2; shift 2 ;;
        --max-drift) DRIFT=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        --) shift; break ;;
        -h|--help) sed -n '2,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0 ;;
        *) die "unknown option: $1 (the command goes after --)" ;;
    esac
done
[[ "$N" =~ ^[0-9]+$ ]] || die "missing -n INSTR"
[ $# -gt 0 ] || die "missing the command (after --)"
DR=${DYNAMORIO_HOME:-}
[ -x "$DR/bin64/drrun" ] || die "set DYNAMORIO_HOME to the DynamoRIO folder (see --help)"
[ -n "$DRIFT" ] || DRIFT=$(( N < 1000000000 ? N : 1000000000 ))
LIB="$REPO/build/libinsts2addr.so"
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
# mismo entorno que gen_ckpt.sh, para que el programa ejecute el mismo codigo
RUN=(setarch -R env GLIBC_TUNABLES="$RMC_NOAVX_TUNABLES" LD_BIND_NOW=1
     "$DR/bin64/drrun" -c "$LIB" "$N" "$HITS" "$DRIFT" "$W/res" -- "$@")
if [ "$DRY" = 1 ]; then echo "[dry-run] (cd $DIR) ${RUN[*]}"; exit 0; fi
if [ ! -f "$LIB" ] || [ "$AQUI/insts2addr.c" -nt "$LIB" ]; then
    mkdir -p "$REPO/build"
    gcc -O2 -Wall -Werror=implicit-function-declaration -shared -fPIC -DLINUX -DX86_64 -I"$DR/include" -I"$DR/ext/include" -o "$LIB" "$AQUI/insts2addr.c" \
        -L"$DR/lib64/release" -L"$DR/ext/lib64/release" -ldrx -ldrreg -ldrmgr -ldrcontainers -ldynamorio \
        -Wl,-rpath,"$DR/lib64/release:$DR/ext/lib64/release" >&2 || die "cannot build $LIB"
fi
( cd "$DIR" && "${RUN[@]}" < "$STDIN" > /dev/null 2> "$W/err" ) || true
[ -f "$W/res" ] || { tail -5 "$W/err" >&2; die "DynamoRIO did not produce a result"; }
source "$W/res"
[ -n "${ADDR:-}" ] || die "the program ends after ${TOTAL:-?} instructions, before $N"
log_info "$ADDR after $INSTS instructions (requested $N, +$(( INSTS - N )))"
[ "${ADDR##*:}" -le "$HITS" ] || log_warn "that point runs ${ADDR##*:} times: the dump will be slow (about 1-2 us each)"
echo "$ADDR"
