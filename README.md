# OSSIM — Simulador concorrente (Trabalho Prático 3)

Sistemas Operativos 2026/2027 — Universidade Lusófona. Autor: Luis Almoster (a22402907).

Dois programas comunicam por *socket* UNIX (`/tmp/scheduler.sock`):

- **`application`**: processo de utilizador. Lê um perfil de *bursts* de um `.csv`
  (tempo de CPU, tempo de E/S e páginas acedidas) e envia pedidos `RUN` / `BLOCK`.
- **`ossim`**: o "SO". Neste trabalho é **concorrente**: tem várias threads e simula
  vários **COREs**.

## Threads do `ossim`

| Thread | Quantas | O que faz | Ficheiro |
|---|---|---|---|
| `main` | 1 | Lê os argumentos, cria o estado partilhado, **lança as outras threads** e fica à espera do Ctrl-C | `ossim.c` |
| `command_worker` | 1 | Aceita aplicações novas e recebe os pedidos `RUN`/`BLOCK` (põe nas filas *ready* / *blocked*) | `workers.c` |
| `block_worker` | 1 | Trata do fim dos bloqueios (E/S) e devolve os processos à fila de comandos | `workers.c` |
| `core_worker` | `--cores N` | Uma por CORE: tira um processo da *ready queue* e simula o seu burst nesse core | `workers.c` |

Cada linha do output diz o instante e a thread que a escreveu, por exemplo
`[t=  1230 ms][CORE 1 ] ...`. As threads também têm nome no Linux: `ps -T -p <pid do ossim>`
mostra `command_worker`, `block_worker`, `core_worker0`, `core_worker1`, ...

A sincronização (locks e variáveis de condição) está descrita em `sim.h`, `scheduler.c`
e `workers.c` e justificada no relatório.

## Compilar (no DOLOS)

```sh
cd ~/workspace/Trabalho3
cmake -S . -B build && cmake --build build
```

## Executar: 2 terminais

**Terminal 1**, o simulador (arranca sempre primeiro):

```sh
./build/ossim --cores 2 --sched MLFQ --vm LRU --vpages 30 --pframes 8 --threshold 1
```

**Terminal 2**, as aplicações, **todas ao mesmo tempo**, com um só comando:

```sh
./lancar.sh scenarios/t3_cpu_a.csv scenarios/t3_cpu_b.csv scenarios/t3_io_a.csv scenarios/t3_io_b.csv
```

(Se aparecer "Permission denied", usar `bash lancar.sh ...`.) O `lancar.sh` lança uma aplicação por `.csv` em simultâneo, mostra as threads do `ossim`
(`ps -T`) e espera que todas terminem. No fim, Ctrl-C no terminal 1 termina o `ossim`
(a `main` acorda as threads, espera por elas com `pthread_join` e sai).

O `run.sh` é o script do código base (não conhece `--cores` nem MLFQ e pode ficar pendurado
quando o `/bin/sh` é o `dash`); para o TP3 usar o `lancar.sh` e o `combinacoes.sh`.

Para correr todas as combinações de uma vez (o `ossim` não pode estar a correr):

```sh
./combinacoes.sh        # resultados em resultados_t3/tabela.md (cerca de 1 minuto)
```

## Argumentos do `ossim`

| Argumento | Omissão | Significado |
|---|---|---|
| `--cores N` | `1` | Nº de COREs simulados = nº de threads `core_worker` (1 a 16) |
| `--sched ALGO` | `FIFO` | Escalonador: `FIFO`, `RR` (time-slice 500 ms) ou `MLFQ` |
| `--vm ALGO` | `FIFO` | Substituição de páginas: `FIFO`, `RANDOM`, `LRU`, `NRU` ou `CLOCK` |
| `--vpages N` | `16` | Sem efeito: o código base cria sempre a tabela de páginas com `MAX_PAGES` = 60 entradas (ver relatório, §8). Os `.csv` usam páginas até 30 |
| `--pframes N` | `10` | Frames físicas (partilhadas por todos os processos e cores) |
| `--threshold N` | `3` | Frames livres mínimas; a memória útil é `pframes - threshold` |
| `--seed N` | — | Semente do `RANDOM`: a sequência de sorteios é reprodutível (com várias aplicações ou cores, a ordem dos acessos à memória não é determinística) |

### Escalonadores

- **FIFO**: não preemptivo; cada core corre o burst até ao fim.
- **RR**: preemptivo; no fim de 500 ms o processo vai para o fim da *ready queue*.
- **MLFQ** (regras dos slides / OSTEP cap. 8): 3 filas, Q2 (prioridade máxima, quantum
  100 ms), Q1 (200 ms) e Q0 (400 ms).
  - Regra 1: corre a fila de maior prioridade; um processo é interrompido se chegar outro
    com mais prioridade.
  - Regra 2: dentro da mesma fila, RR.
  - Regra 3: um processo novo entra em Q2.
  - Regra 4: quando gasta o quantum da sua fila (somando todos os bursts), desce uma fila.
  - Regra 5: quando passaram pelo menos 2 s desde o boost anterior, todos voltam para Q2.

  O `nice` dos `.csv` não é usado: a aplicação não o envia ao `ossim` (ver `FORMATO_CSV.md`).

## Cenários (`scenarios/`)

| Ficheiro | O que mostra |
|---|---|
| `t3_1s.csv` | 2 cópias em simultâneo: ~2 s com `--cores 1`, ~1 s com `--cores 2` (os cores correm em paralelo) |
| `t3_cpu_a.csv`, `t3_cpu_b.csv` | Aplicações CPU-bound (bursts de 1200 ms): mostram o time-slice do RR e a descida de fila no MLFQ |
| `t3_io_a.csv`, `t3_io_b.csv` | Aplicações interativas (6 bursts de 50 ms de CPU, com 300 ms de E/S entre eles): mostram a diferença entre FIFO, RR e MLFQ no tempo de resposta |
| `slides.csv`, `bit_r.csv`, `belady.csv`, `loop.csv`, `hot*.csv`, `dirty.csv`, `app1-3.csv`, `basico.csv` | Cenários do Trabalho 2 para os algoritmos de substituição de páginas (ver o cabeçalho de cada ficheiro) |

Formato dos ficheiros: `FORMATO_CSV.md`.

## Entrega

```sh
cmake --build build --target archive     # cria build/entrega.zip
unzip -l build/entrega.zip
```

## Protocolo `application` ⇄ `ossim`

```
Simulador                           Aplicações
   | <---- App1 RUN (tempo, páginas) -- |
   | ----- App1 ACK (relógio) --------> |
   | ----- App1 DONE (relógio) -------> |   (enviado pelo core que correu o burst)
   | <---- App1 BLOCK (tempo) --------- |
   | ----- App1 ACK (relógio) --------> |
   | ----- App1 DONE (relógio) -------> |   (enviado pelo block_worker)
```
