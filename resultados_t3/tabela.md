# Resultados do Trabalho 3

4 aplicações lançadas ao mesmo tempo (t3_cpu_a, t3_cpu_b, t3_io_a, t3_io_b).
Memória: `--vpages 30 --pframes 8 --threshold 1 --seed 1`. Tempos em segundos ("Elapsed" de cada aplicação).

## Todas as combinações escalonador x substituição de páginas (--cores 2)

| Escalonador | Memória | io_a | io_b | cpu_a | cpu_b | acessos | faults | swap-in | swap-out | erros |
|---|---|---|---|---|---|---|---|---|---|---|
| FIFO | FIFO | 3.786 | 3.785 | 2.518 | 2.602 | 30 | 26 | 8 | 13 | 0 |
| FIFO | RANDOM | 3.668 | 3.722 | 2.627 | 2.508 | 30 | 24 | 6 | 11 | 0 |
| FIFO | LRU | 3.725 | 3.704 | 2.617 | 2.527 | 30 | 26 | 8 | 13 | 0 |
| FIFO | NRU | 3.788 | 3.744 | 2.627 | 2.588 | 30 | 26 | 8 | 12 | 0 |
| FIFO | CLOCK | 3.678 | 3.805 | 2.644 | 2.520 | 30 | 26 | 8 | 13 | 0 |
| RR | FIFO | 2.626 | 2.627 | 2.826 | 2.826 | 30 | 28 | 10 | 18 | 0 |
| RR | RANDOM | 2.625 | 2.625 | 2.826 | 2.826 | 30 | 25 | 7 | 13 | 0 |
| RR | LRU | 2.944 | 2.944 | 2.782 | 2.783 | 30 | 26 | 8 | 14 | 0 |
| RR | NRU | 2.582 | 2.944 | 2.782 | 2.783 | 30 | 27 | 9 | 15 | 0 |
| RR | CLOCK | 2.624 | 2.635 | 2.835 | 2.825 | 30 | 28 | 10 | 18 | 0 |
| MLFQ | FIFO | 2.100 | 2.100 | 2.832 | 2.832 | 30 | 26 | 8 | 16 | 0 |
| MLFQ | RANDOM | 1.943 | 1.995 | 2.746 | 2.897 | 30 | 27 | 9 | 16 | 0 |
| MLFQ | LRU | 1.919 | 2.153 | 2.904 | 2.834 | 30 | 26 | 8 | 16 | 0 |
| MLFQ | NRU | 2.114 | 2.115 | 2.815 | 2.815 | 30 | 26 | 8 | 15 | 0 |
| MLFQ | CLOCK | 2.030 | 1.918 | 2.717 | 2.902 | 30 | 26 | 8 | 16 | 0 |

## Número de cores (--sched RR --vm LRU)

| Cores | io_a | io_b | cpu_a | cpu_b |
|---|---|---|---|---|
| 1 | 4.962 | 5.415 | 5.163 | 5.364 |
| 2 | 2.577 | 2.926 | 2.777 | 2.769 |
| 4 | 1.852 | 1.851 | 2.512 | 2.512 |
