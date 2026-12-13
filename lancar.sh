#!/usr/bin/env bash
# lancar.sh - lança VÁRIAS aplicações AO MESMO TEMPO (uma por ficheiro .csv).
#
# Uso (com o ossim já a correr noutro terminal):
#   ./lancar.sh scenarios/t3_cpu_a.csv scenarios/t3_cpu_b.csv scenarios/t3_io_a.csv scenarios/t3_io_b.csv
#
# Todas as aplicações arrancam no mesmo instante (cada uma em segundo plano, com &).
# O script mostra as threads do ossim (ps -T) e espera que todas as aplicações acabem.
#
# Na defesa bastam 2 terminais:
#   terminal 1: ./build/ossim --cores 2 --sched RR --vm LRU ...
#   terminal 2: ./lancar.sh <ficheiros .csv>

BUILD_DIR="${BUILD_DIR:-build}"

if [ $# -lt 1 ]; then
    echo "Uso: $0 ficheiro1.csv [ficheiro2.csv ...]"
    echo "Lança uma aplicação por ficheiro, todas ao mesmo tempo (o ossim tem de estar a correr)."
    exit 1
fi
if [ ! -x "$BUILD_DIR/application" ]; then
    echo "Não encontro $BUILD_DIR/application: compile primeiro (cmake --build build)." >&2
    exit 1
fi
if [ ! -S /tmp/scheduler.sock ]; then
    echo "O ossim não está a correr (não existe /tmp/scheduler.sock). Arranque-o primeiro noutro terminal." >&2
    exit 1
fi
for f in "$@"; do
    [ -f "$f" ] || { echo "Ficheiro não encontrado: $f" >&2; exit 1; }
done

echo "== A lançar $# aplicações ao mesmo tempo =="
PIDS=()
for f in "$@"; do
    "$BUILD_DIR/application" "$f" &
    PIDS+=($!)
    echo "   lançada: $f (pid $!)"
done

# Mostra as threads do ossim enquanto as aplicações correm
sleep 0.3
OSSIM_PID=$(pgrep -x ossim | head -n 1)
if [ -n "$OSSIM_PID" ]; then
    echo "== Threads do ossim (pid $OSSIM_PID): uma linha por thread =="
    ps -T -p "$OSSIM_PID" -o spid=TID,comm=THREAD
fi

# Espera que TODAS as aplicações terminem
wait "${PIDS[@]}"
echo "== Todas as aplicações terminaram =="
