#!/usr/bin/env bash
# combinacoes.sh - corre o simulador com TODAS as combinações de escalonador
# (FIFO, RR, MLFQ) x substituição de páginas (FIFO, RANDOM, LRU, NRU, CLOCK),
# sempre com 4 aplicações lançadas ao mesmo tempo, e mostra os resultados.
# Também compara 1, 2 e 4 cores. Demora cerca de 1-2 minutos.
#
# Uso:   ./combinacoes.sh            (o ossim NÃO pode estar a correr: o script arranca-o)
# Saída: resultados_t3/tabela.md e os logs em resultados_t3/logs/

BUILD_DIR="${BUILD_DIR:-build}"
OUT="${OUT:-resultados_t3}"
mkdir -p "$OUT/logs"
APPS="scenarios/t3_cpu_a.csv scenarios/t3_cpu_b.csv scenarios/t3_io_a.csv scenarios/t3_io_b.csv"
MEM="--vpages 30 --pframes 8 --threshold 1 --seed 1"

if pgrep -x ossim >/dev/null; then
    echo "Já há um ossim a correr: termine-o primeiro (Ctrl-C)." >&2
    exit 1
fi

# corre_um <nome_log> <args do ossim...> ; lança as 4 aplicações ao mesmo tempo
corre_um() {
    local nome="$1"; shift
    rm -f /tmp/scheduler.sock
    "$BUILD_DIR/ossim" "$@" > "$OUT/logs/$nome-ossim.log" 2>&1 &
    local ossim_pid=$!
    for _ in $(seq 50); do [ -S /tmp/scheduler.sock ] && break; sleep 0.1; done
    local pids=()
    for f in $APPS; do
        "$BUILD_DIR/application" "$f" >> "$OUT/logs/$nome-apps.log" 2>&1 &
        pids+=($!)
    done
    wait "${pids[@]}"
    sleep 0.3
    kill -INT "$ossim_pid"; wait "$ossim_pid"
}

# elapsed <log das apps> <nome da app> -> segundos
elapsed() { grep -a "finished at time" "$1" | grep -a "Application $2 " | sed -E 's/.*Elapsed: ([0-9.]+).*/\1/'; }

{
echo "# Resultados do Trabalho 3"
echo
echo "4 aplicações lançadas ao mesmo tempo (t3_cpu_a, t3_cpu_b, t3_io_a, t3_io_b)."
echo "Memória: \`$MEM\`. Tempos em segundos (\"Elapsed\" de cada aplicação)."
echo
echo "## Todas as combinações escalonador x substituição de páginas (--cores 2)"
echo
echo "| Escalonador | Memória | io_a | io_b | cpu_a | cpu_b | acessos | faults | swap-in | swap-out | erros |"
echo "|---|---|---|---|---|---|---|---|---|---|---|"
} > "$OUT/tabela.md"

for s in FIFO RR MLFQ; do
    for v in FIFO RANDOM LRU NRU CLOCK; do
        nome="$s-$v"
        rm -f "$OUT/logs/$nome-"*.log
        echo "a correr --sched $s --vm $v ..."
        corre_um "$nome" --cores 2 --sched "$s" --vm "$v" $MEM
        A="$OUT/logs/$nome-apps.log"; O="$OUT/logs/$nome-ossim.log"
        st=$(grep -a "stats:" "$O" | tail -n 1 | sed -E 's/.*accesses=([0-9]+) faults=([0-9]+) swap-in=([0-9]+) swap-out=([0-9]+).*/\1 | \2 | \3 | \4/')
        erros=$(grep -a -c -E "ERROR|Expected|invalid|Failed" "$O" "$A" | awk -F: '{s+=$2} END {print s}')
        echo "| $s | $v | $(elapsed "$A" t3_io_a) | $(elapsed "$A" t3_io_b) | $(elapsed "$A" t3_cpu_a) | $(elapsed "$A" t3_cpu_b) | $st | $erros |" >> "$OUT/tabela.md"
    done
done

{
echo
echo "## Número de cores (--sched RR --vm LRU)"
echo
echo "| Cores | io_a | io_b | cpu_a | cpu_b |"
echo "|---|---|---|---|---|"
} >> "$OUT/tabela.md"
for c in 1 2 4; do
    nome="cores$c"
    rm -f "$OUT/logs/$nome-"*.log
    echo "a correr --cores $c ..."
    corre_um "$nome" --cores "$c" --sched RR --vm LRU $MEM
    A="$OUT/logs/$nome-apps.log"
    echo "| $c | $(elapsed "$A" t3_io_a) | $(elapsed "$A" t3_io_b) | $(elapsed "$A" t3_cpu_a) | $(elapsed "$A" t3_cpu_b) |" >> "$OUT/tabela.md"
done

echo
cat "$OUT/tabela.md"
