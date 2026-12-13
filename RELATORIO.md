# Trabalho Prático 3: Simulador concorrente

**Sistemas Operativos 2026/27, Universidade Lusófona**

## 1. Identificação

- **Autor:** Luis Almoster, n.º a22402907 (trabalho individual)
- **Repositório GitHub:** https://github.com/luisrdsba/trabalho3_SO_2026

## 2. O que foi feito

O ponto de partida foi o Trabalho Prático 2 (escalonador FIFO e RR, e os algoritmos de
substituição de páginas FIFO, RANDOM, LRU, NRU e CLOCK, com os `printf` de demonstração).
Sobre ele foi feito:

| Tarefa do enunciado | Onde |
|---|---|
| 1. Escalonadores RR e MLFQ; algoritmos RANDOM, LRU, NRU e CLOCK (`--sched`, `--vm`) | `scheduler.c` (RR, MLFQ), `virtmem.c` (do TP2) |
| 2. `main()` cria as threads `core_worker`, `command_worker` e `block_worker`; `--cores N` | `ossim.c`, `workers.c` |
| 3. Locks nas estruturas partilhadas e variáveis de condição para esperar | `sim.h`, `scheduler.c`, `workers.c` |
| 4. Ficheiros de input para qualquer combinação escalonador × memória | `scenarios/t3_*.csv` (+ cenários do TP2) e `combinacoes.sh` |
| 5. Ficheiros e scripts com várias aplicações em simultâneo | `lancar.sh`, `combinacoes.sh` |
| 6. `printf`s que mostram o escalonamento, a memória e as threads | `logmsg()` em `log.c`; todas as linhas escritas pelas threads têm instante e thread |

Ficheiros novos: `sim.h` (estado partilhado), `workers.c` (rotinas das threads), `log.c/.h`
(escrita de linhas a partir de várias threads), `lancar.sh`, `combinacoes.sh` e os cenários
`t3_*.csv`. Alterados: `ossim.c`, `scheduler.c/.h`, `pcb.h`, `queue.c/.h`, `virtmem.c` e
`CMakeLists.txt` (ligação com `-pthread`).

## 3. Lançamento das threads no ossim

O simulador do TP2 fazia tudo num só ciclo na `main()`: de 10 em 10 ms chamava
`check_new_commands`, `check_blocked_queue` e o escalonador de um único CPU. No TP3 esse
ciclo foi dividido em threads independentes:

| Thread | Quantas | Rotina | Nome (`ps -T`) | Faz |
|---|---|---|---|---|
| main | 1 | `main()` | `ossim` | Cria o estado partilhado, lança as outras threads, espera pelo Ctrl-C, avisa-as para terminarem e espera por elas (`pthread_join`) |
| command_worker | 1 | `command_worker()` | `command_worker` | Aceita aplicações e recebe `RUN`/`BLOCK` (era `check_new_commands`) |
| block_worker | 1 | `block_worker()` | `block_worker` | Trata do fim dos bloqueios (era `check_blocked_queue`) |
| core_worker | `--cores N` | `core_worker()` | `core_worker0`, `core_worker1`, ... | Tira um processo da *ready queue* e simula o burst nesse core |

**Como são lançadas** (`ossim.c`):

1. A `main` lê os argumentos (incluindo `--cores N`), ignora o SIGPIPE e bloqueia os sinais
   SIGINT e SIGTERM com `pthread_sigmask`. As threads criadas a seguir herdam esta máscara,
   por isso só a `main` recebe o Ctrl-C.
2. Cria o estado partilhado `sim_t` (filas, locks, variáveis de condição e memória
   virtual) e o socket do servidor, e põe o relógio a zero (`reset_time`).
3. Cria as threads com `pthread_create`: primeiro a `command_worker`, depois a
   `block_worker` e, num ciclo, uma `core_worker` por core. Cada thread recebe um
   `worker_arg_t` com o apontador para o `sim_t` e, nas `core_worker`, o número do core.
4. Cada thread, ao arrancar, dá um nome a si própria (`pthread_setname_np`) e escreve o seu
   `tid` (o número da thread no Linux).
5. A `main` fica bloqueada em `sigwait` até ao Ctrl-C, sem gastar CPU. Depois põe
   `sim_a_correr = 0`, acorda todas as threads que estão a dormir em variáveis de condição
   (`pthread_cond_broadcast`) e espera que terminem (`pthread_join`).

**Como se demonstra que são threads independentes:**

- O `lancar.sh` mostra `ps -T -p <pid do ossim>`: aparece uma linha por thread, cada uma com
  o seu TID e nome (`command_worker`, `block_worker`, `core_worker0`, `core_worker1`).
- Cada linha do output tem o nome da thread que a escreveu, por exemplo `[CORE 0 ]`,
  `[CORE 1 ]`, `[CMD    ]` e `[BLOCK  ]`. Com `--cores 2`, veem-se dois bursts a correr ao
  mesmo tempo, um em cada core.
- O tempo também o prova (cenário `t3_1s.csv`, duas aplicações de 1 s lançadas ao mesmo
  tempo): com `--cores 1` uma termina a ~1 s e a outra a ~2 s; com `--cores 2` terminam as
  duas a ~1 s.

## 4. Mecanismos de sincronização

### 4.1 O que é partilhado e como está protegido

| Estrutura partilhada | Threads que a usam | Proteção |
|---|---|---|
| `command_queue` | command (põe as aplicações novas; lê e retira), core (põe no fim de um burst), block (põe no fim de um bloqueio) | mutex `command_lock` |
| `ready` (1 fila no FIFO/RR, 3 filas no MLFQ) | command (põe após RUN), core (retira; volta a pôr quando o quantum acaba ou, no MLFQ, quando é interrompido pela regra 1) | mutex `ready.lock` + variável de condição `ready.nao_vazia` |
| `blocked_queue` | command (põe após BLOCK), block (retira) | mutex `blocked_lock` + variável de condição `bloqueados_cond` |
| Memória virtual (frames, swap, estrutura de evicção, contadores, relógio lógico e as tabelas de páginas de todos os processos) | core (`handle_pages`), command (`free_pages` quando uma aplicação termina) | mutex `vm_lock` |
| `sim_a_correr` (fim do programa) | todas | variável atómica (`atomic_int`) |
| PCB de cada processo (exceto a tabela de páginas) | quem o tirou de uma fila | não precisa de lock próprio (ver 4.4) |
| `stdout` (as linhas do output) | todas | mutex `log_lock` em `logmsg()`; cada linha é um só `printf` |

### 4.2 Exclusão mútua: locks (mutex)

Cada fila tem o seu próprio lock, e a memória virtual tem outro. Um lock para tudo também
seria correto, mas faria esperar threads que não estão em conflito: por exemplo, a
`command_worker` a ler pedidos e um core a tirar um processo da *ready queue*. Com um lock
por estrutura, só esperam as threads que usam a mesma estrutura.

**Memória virtual: mutex e não rwlock.** Um *reader-writer lock* só compensa quando há
muitas operações que só leem. Aqui não há: até um *hit* escreve (atualiza o
`last_accessed`, o bit R e os contadores), e todos os algoritmos de substituição alteram a
estrutura de evicção. Com um rwlock, todas as operações pediriam o *write lock* e o
resultado seria igual a um mutex, mas mais caro.

**Granularidade na memória virtual.** O `vm_lock` é obtido uma vez por burst, para todos os
acessos desse burst (em `executar()`). Era possível obtê-lo e largá-lo em cada acesso, ou
ter um lock por frame, mas:

- a substituição de páginas é global: o algoritmo percorre as frames de todos os processos
  e mexe em várias ao mesmo tempo. Com um lock por frame era preciso adquirir vários locks,
  o que traz risco de deadlock;
- assim, o output dos acessos de um burst sai seguido, e lê-se melhor na defesa;
- o que demora (os ticks do burst) é feito fora deste lock, por isso os cores continuam a
  correr em paralelo.

### 4.3 Esperar por condições: variáveis de condição

- **`ready.nao_vazia`**: um core sem trabalho chama `pthread_cond_wait` e dorme, sem gastar
  CPU, até `ready_put` fazer `pthread_cond_signal`. Usa-se `signal` (acorda pelo menos
  uma thread, normalmente só uma; slide 27) e não `broadcast`, porque entrou só um processo e só
  um core o pode correr. Como o `signal` pode acordar mais do que uma, o `while` volta a testar.
- **`bloqueados_cond`**: o `block_worker` dorme enquanto não há processos bloqueados. A
  `command_worker` assinala quando põe um processo na fila. Quando há bloqueados, o
  `block_worker` verifica-os de 10 em 10 ms (um tick).
- **A condição testa-se num `while`, não num `if`** (semântica Mesa, slides 76 e 29). Quando
  uma thread acorda, outra pode já ter levado o processo; por isso volta a testar.
- **Fim do programa:** a `main` faz `pthread_cond_broadcast` nas duas variáveis para acordar
  todas as threads que estão à espera. O `while` também testa `sim_a_correr`.

**Alternativas consideradas:**

- *Espera ativa* (`while (fila vazia);`): gastaria um core real só a esperar (slide 30).
- *Semáforos* (como no produtor/consumidor dos slides 103-104): também resolviam a espera na
  *ready queue* (um semáforo contador com o nº de processos prontos), mas o enunciado pede
  variáveis de condição. Além disso, no MLFQ a decisão depende de qual fila tem processos, e
  isso exprime-se melhor com uma condição testada com o lock fechado.

### 4.4 O PCB: passagem de testemunho

O PCB não tem lock próprio. Em cada momento ele está numa só fila, ou nas mãos de uma só
thread (a que o tirou da fila). Só essa thread lhe mexe, até o pôr noutra fila. Como pôr e
tirar de uma fila é feito com o lock dessa fila fechado, a passagem do PCB de uma thread
para outra fica sincronizada. Enquanto o PCB está numa fila, só se lhe mexe com o lock
dessa fila fechado (por exemplo, o boost do MLFQ). Isto evita um lock por PCB e o risco de
deadlock que isso traria.

**Exceção: a tabela de páginas.** Como a substituição de páginas é global, um core pode
escolher como vítima uma página de **outro** processo e alterar a PTE dele (`present`,
`pfn`), mesmo que esse processo esteja noutro core. Por isso as tabelas de páginas fazem
parte da memória virtual e só são acedidas com o `vm_lock` fechado (4.1).

### 4.5 Deadlock: nunca dois locks de estruturas ao mesmo tempo

No código base, `check_new_commands` percorria a fila de comandos e, a meio, punha processos
na fila de bloqueados. `check_blocked_queue` percorria a fila de bloqueados e, a meio, punha
processos na fila de comandos. Com um lock por fila, isto seria:

- command_worker: tem `command_lock` e pede `blocked_lock`;
- block_worker: tem `blocked_lock` e pede `command_lock`.

Isto forma uma **espera circular** (slide 126), uma das 4 condições de deadlock (slide 128).
A solução foi que **nenhuma thread pede o lock de uma estrutura (`command_lock`,
`ready.lock`, `blocked_lock`, `vm_lock`) enquanto tem outro destes fechado**. Cada thread
retira os processos da sua fila para uma lista local, larga o lock e só depois os põe
noutra fila (com o lock dessa fila). `tratar_pedidos()` e `block_worker()`, em `workers.c`,
fazem isto em duas fases. Assim não há *hold-and-wait* entre estes locks, e não se pode
formar um ciclo.

A única exceção é o `log_lock` (4.6). É pedido com outros locks fechados (por exemplo, para
escrever o estado da *ready queue*), mas é sempre o último: dentro dele não se pede nenhum
outro. Há portanto uma ordem global (qualquer lock → `log_lock`), que é a prevenção da
espera circular do slide 129.

### 4.6 Outras decisões

- **Nunca se dorme com um lock fechado.** As esperas dos ticks (`clock_nanosleep` nos cores e
  `usleep` na `command_worker` e na `block_worker`) são feitas sempre fora dos locks.
- **O ACK é enviado antes de pôr o processo na fila.** No código base, o ACK era enviado
  depois. A `command_worker` e as `core_worker` são threads diferentes (mesmo com 1 core),
  por isso um core podia correr o processo e enviar o DONE antes do ACK, e a aplicação dava
  erro ("Expected ACK, received DONE"). Além disso, depois de entrar na fila, o PCB já
  pertence a outra thread (4.4).
- **O DONE é enviado antes de pôr o processo na fila de comandos**, pela razão da posse: a
  partir desse momento, a `command_worker` pode libertar o PCB (se a aplicação tiver fechado
  a ligação).
- **`command_worker` usa polling.** Os sockets são não bloqueantes, e a thread verifica-os de
  10 em 10 ms; o `block_worker` também verifica os bloqueados de 10 em 10 ms (mas dorme na
  variável de condição quando não há nenhum). Não é espera ativa: com o ossim parado, o
  consumo de CPU é desprezável. As alternativas seriam `poll()`/`select()` (bloqueia até haver
  dados em algum socket) e `pthread_cond_timedwait` até ao fim do bloqueio mais próximo.
  Manteve-se o polling por ser o mecanismo do código base e por o custo ser pequeno.
- **Aplicação que termina a meio de um burst.** Em cada tick, o core espreita o socket
  (`recv` com `MSG_PEEK | MSG_DONTWAIT`, em `aplicacao_fechou()`). Durante o burst a
  aplicação não envia nada, por isso isto não tira dados a ninguém. Se a ligação foi
  fechada (ex.: `kill -9` da aplicação), o core larga o processo e põe-no na fila de
  comandos; a `command_worker` deteta o fecho e liberta a memória e o PCB. Sem isto, o core
  ficava ocupado até ao fim do burst de um processo que já não existe.
- **SIGPIPE é ignorado**, para que escrever num socket de uma aplicação que já fechou não
  termine o ossim.
- **Output.** Cada linha é escrita com o lock `log_lock` fechado, para sair pela ordem dos
  instantes. É sempre o último lock a ser obtido (dentro dele não se pede nenhum outro), por
  isso não cria risco de deadlock. Quando o output vai para um ficheiro, o `stdout` usa um
  buffer grande, para que escrever o log não atrase a simulação.

### 4.7 Verificação

O ossim foi compilado com o **ThreadSanitizer** (`-fsanitize=thread`), que deteta acessos à
mesma variável por várias threads sem sincronização (*data races*) e inversões de ordem de
locks. Correram-se os 3 escalonadores com vários algoritmos de memória, 3 e 4 cores e até 8
aplicações em simultâneo, e também um Ctrl-C a meio de uma execução. Resultado: **0 avisos**.
Como controlo, um programa com uma corrida conhecida (`x++` em duas threads) foi detetado.

Também se testou matar uma aplicação (`kill -9`) a meio de um burst, com os 3 escalonadores:
o core é libertado no tick seguinte e a outra aplicação continua normalmente.

Isto não é uma prova de que não há erros de concorrência: o ThreadSanitizer só analisa as
execuções que aconteceram. A garantia vem do desenho (4.1 a 4.5); os testes confirmam-no
nos casos executados.

## 5. Escalonadores

O tempo de CPU é simulado por ticks de 10 ms. Em cada tick, o core dorme até ao instante
absoluto do tick seguinte (`clock_nanosleep` com `TIMER_ABSTIME`, em `esperar_tick()`) e soma
10 ms ao burst do processo. Cada core escolhe, a partir da *ready queue* partilhada, o processo a
correr:

- **FIFO**: não preemptivo; o primeiro da fila corre o burst até ao fim.
- **RR**: o processo corre no máximo 500 ms (time-slice); se o burst não acabou, vai para o
  fim da *ready queue*.
- **MLFQ** (OSTEP cap. 8 e slides de escalonamento, MLFQ), com 3 filas: Q2 (prioridade
  máxima, quantum 100 ms), Q1 (200 ms) e Q0 (400 ms). Como nos slides, quanto mais baixa a prioridade, maior o
  quantum.
  - Regra 1: o core escolhe a fila de maior prioridade não vazia. A cada tick, verifica se
    há um processo com mais prioridade à espera; se há, interrompe o atual. Com vários
    cores, só cede o core que corre a prioridade mais baixa (em empate, o de número mais
    baixo), e nenhum se houver um core livre: um processo que chega provoca no máximo uma
    interrupção (`mlfq_verificar_core()`, com a prioridade de cada core em `prio_core[]`).
  - Regra 2: dentro da mesma fila, os processos alternam (RR).
  - Regra 3: um processo novo entra em Q2.
  - Regra 4: o tempo gasto numa fila acumula entre bursts, mesmo com E/S pelo meio. Quando
    chega ao quantum dessa fila, o processo desce uma fila. Isto impede um processo de
    "enganar" o escalonador fazendo E/S mesmo antes de o quantum acabar.
  - Regra 5: quando passaram pelo menos 2 s desde o boost anterior, todos voltam para Q2.
    O teste é feito sempre que uma thread usa a *ready queue* (`ready_put`, `ready_get` e,
    a cada tick, `mlfq_verificar_core`). Os que estão na *ready queue* sobem logo; os que
    estão a correr sobem no tick seguinte e recebem o quantum inteiro de Q2; os bloqueados
    ou à espera de comando sobem quando voltarem à *ready queue*. O primeiro
    período conta desde o arranque do ossim: se as aplicações forem lançadas mais de 2 s
    depois, o boost n.º 1 aparece logo à chegada do primeiro processo, com as filas vazias.

  O `nice` não é usado: a aplicação não o envia ao ossim (ver `FORMATO_CSV.md`).

As decisões de escalonamento aparecem no output com o estado da *ready queue* no momento da
decisão, por exemplo:
`ESCOLHA MLFQ: pid=731 (primeiro da fila não vazia de maior prioridade, Q1; ...) | ready antes: Q2=[] Q1=[731] Q0=[]`.

## 6. Cenários e scripts

| Ficheiro | Objetivo |
|---|---|
| `t3_1s.csv` | Um burst de 1 s. Duas cópias ao mesmo tempo mostram o paralelismo dos cores |
| `t3_cpu_a.csv`, `t3_cpu_b.csv` | CPU-bound: 2 bursts de 1200 ms. Mostram o time-slice do RR e a descida de fila do MLFQ |
| `t3_io_a.csv`, `t3_io_b.csv` | Interativas: 6 bursts de 50 ms de CPU, com 300 ms de E/S entre eles (5 bloqueios). Mostram o tempo de resposta em cada escalonador |
| Cenários do TP2 (`slides`, `bit_r`, `belady`, ...) | Demonstração dos algoritmos de substituição de páginas |
| `lancar.sh` | Lança várias aplicações **ao mesmo tempo** (o ossim corre noutro terminal) e mostra as threads |
| `combinacoes.sh` | Corre as 15 combinações escalonador × memória e compara 1, 2 e 4 cores |

As 4 aplicações `t3_*` usam, no total, 18 páginas distintas (1-6, 11-16, 21-23, 24-26),
e a memória útil é de 7 frames (`--pframes 8 --threshold 1`). Por isso há substituições de
páginas em todas as combinações, muitas vezes com a vítima a pertencer a outro processo.
(Cada processo tem a sua tabela de páginas; os números diferentes só servem para os
distinguir no log.)

## 7. Resultados

`./combinacoes.sh`, corrido no computador do autor (Linux): 4 aplicações lançadas ao mesmo
tempo, `--cores 2`, `--vpages 30 --pframes 8 --threshold 1 --seed 1`. Os tempos são o
`Elapsed` de cada aplicação, em segundos. Uma aplicação interativa precisa de pelo menos
1,8 s (0,3 s de CPU e 1,5 s de E/S). Nas 15 execuções houve 0 erros. A tabela gerada e os logs
completos estão em `resultados_t3/` (incluídos na entrega) e podem ser gerados outra vez
com `./combinacoes.sh`.

| Escalonador | Memória | io_a | io_b | cpu_a | cpu_b | acessos | faults | swap-in | swap-out |
|---|---|---|---|---|---|---|---|---|---|
| FIFO | FIFO | 3,786 | 3,785 | 2,518 | 2,602 | 30 | 26 | 8 | 13 |
| FIFO | RANDOM | 3,668 | 3,722 | 2,627 | 2,508 | 30 | 24 | 6 | 11 |
| FIFO | LRU | 3,725 | 3,704 | 2,617 | 2,527 | 30 | 26 | 8 | 13 |
| FIFO | NRU | 3,788 | 3,744 | 2,627 | 2,588 | 30 | 26 | 8 | 12 |
| FIFO | CLOCK | 3,678 | 3,805 | 2,644 | 2,520 | 30 | 26 | 8 | 13 |
| RR | FIFO | 2,626 | 2,627 | 2,826 | 2,826 | 30 | 28 | 10 | 18 |
| RR | RANDOM | 2,625 | 2,625 | 2,826 | 2,826 | 30 | 25 | 7 | 13 |
| RR | LRU | 2,944 | 2,944 | 2,782 | 2,783 | 30 | 26 | 8 | 14 |
| RR | NRU | 2,582 | 2,944 | 2,782 | 2,783 | 30 | 27 | 9 | 15 |
| RR | CLOCK | 2,624 | 2,635 | 2,835 | 2,825 | 30 | 28 | 10 | 18 |
| MLFQ | FIFO | 2,100 | 2,100 | 2,832 | 2,832 | 30 | 26 | 8 | 16 |
| MLFQ | RANDOM | 1,943 | 1,995 | 2,746 | 2,897 | 30 | 27 | 9 | 16 |
| MLFQ | LRU | 1,919 | 2,153 | 2,904 | 2,834 | 30 | 26 | 8 | 16 |
| MLFQ | NRU | 2,114 | 2,115 | 2,815 | 2,815 | 30 | 26 | 8 | 15 |
| MLFQ | CLOCK | 2,030 | 1,918 | 2,717 | 2,902 | 30 | 26 | 8 | 16 |

**Escalonadores** (tempo das aplicações interativas):

- **FIFO**: cerca de 3,7-3,8 s. Os dois cores ficam ocupados com bursts de 1200 ms, e as
  interativas esperam que eles acabem.
- **RR**: cerca de 2,6-2,9 s. Esperam no máximo um time-slice de 500 ms. A variação entre
  linhas depende de as interativas chegarem logo antes ou logo depois do fim de um
  time-slice.
- **MLFQ**: cerca de 1,9-2,15 s, perto do mínimo de 1,8 s. Ficam nas filas de cima e, pela
  regra 1, interrompem logo os CPU-bound que desceram para Q0. Os ~100 ms a mais de algumas
  linhas vêm do boost (regra 5) aos 2 s: nesse momento, os CPU-bound que estão a correr
  também sobem para Q2 e, como ficam com a mesma prioridade das interativas, estas esperam
  pelo fim do quantum de Q2 (100 ms, regra 2). É o preço do boost, que existe para evitar
  starvation dos CPU-bound.

As CPU-bound ficam um pouco mais lentas no RR e no MLFQ (2,7-2,9 s contra 2,5-2,65 s no
FIFO), porque cedem o core mais vezes. É o compromisso entre tempo de resposta e tempo de
execução dos slides de escalonamento (RR e MLFQ).

**Número de cores** (`--sched RR --vm LRU`):

| Cores | io_a | io_b | cpu_a | cpu_b |
|---|---|---|---|---|
| 1 | 4,962 | 5,415 | 5,163 | 5,364 |
| 2 | 2,577 | 2,926 | 2,777 | 2,769 |
| 4 | 1,852 | 1,851 | 2,512 | 2,512 |

Com 2 cores os tempos caem para cerca de metade. Com 4 cores (um por aplicação) ninguém
espera: as interativas ficam perto do mínimo (~1,85 s; os ~50 ms a mais vêm do polling de
10 ms da `command_worker` e da `block_worker`) e as CPU-bound só precisam do seu próprio
tempo de CPU (2,4 s + 0,1 s de E/S).

Teste mais simples, com `t3_1s.csv` (2 cópias lançadas ao mesmo tempo): com `--cores 1`,
Elapsed 1,001 s e 2,001 s; com `--cores 2`, 1,000 s e 1,000 s.

**Memória:** com várias aplicações, os totais de faults e swaps variam um pouco de execução
para execução. A ordem pela qual os cores acedem à memória depende do instante em que cada
aplicação se liga e dos tempos reais das threads. A comparação detalhada dos algoritmos de
substituição está no TP2, com 1 aplicação e cenários deterministas. Com **1 aplicação**, os
resultados de memória não dependem do escalonador nem do número de cores, porque as páginas
de um burst são acedidas uma só vez, quando ele entra num core (mesmo que depois seja
interrompido). Verificou-se: `slides.csv` com `--pframes 4 --threshold 1` dá FIFO 7, LRU 5,
NRU 6 e CLOCK 7 faults com `--sched FIFO`, `RR` e `MLFQ` e `--cores 2`, exatamente como no
TP2. Por isso, os cenários do TP2 servem para demonstrar cada algoritmo de memória com
qualquer escalonador.

## 8. Limitações

- O tempo é real (ticks de 10 ms). Cada tick dorme até um instante absoluto
  (`clock_nanosleep`), para os atrasos não se acumularem; ainda assim, os tempos variam
  alguns ms entre execuções.
- Com várias aplicações, a ordem dos acessos à memória depende da ordem de chegada (ver 7).
- `receive_msg` (código base) assume que uma mensagem chega inteira. Num socket UNIX local,
  com mensagens deste tamanho, isso acontece na prática.
- Os tempos dos bursts são contados em ticks de 10 ms: um burst que não seja múltiplo de
  10 ms é arredondado para cima (todos os cenários usam múltiplos de 10).
- No Ctrl-C, os PCBs que estão a meio de um burst não são libertados explicitamente (o
  sistema operativo liberta tudo quando o processo termina). Um segundo Ctrl-C termina o
  ossim de imediato.
- `--vpages` continua sem efeito: o código base cria sempre a tabela de páginas com 60
  entradas (`MAX_PAGES`).
