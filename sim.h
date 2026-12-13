//
// Estado partilhado do simulador concorrente (Trabalho 3).
//
// Todas as threads recebem um apontador para a mesma estrutura sim_t.
// Para cada estrutura partilhada fica indicado o lock que a protege.
//

#ifndef SIM_H
#define SIM_H

#include <pthread.h>
#include <stdatomic.h>

#include "queue.h"
#include "scheduler.h"
#include "virtmem_types.h"

typedef struct {
    // Fila de comandos: processos à espera da próxima instrução (RUN/BLOCK).
    //   Usada por: command_worker (põe as aplicações novas; lê/retira),
    //   core_worker (põe no fim de um burst) e block_worker (põe no fim de um bloqueio).
    queue_t         command_queue;
    pthread_mutex_t command_lock;

    // Fila de prontos (com lock e variável de condição próprios, ver scheduler.h).
    //   Usada por: command_worker (põe após RUN) e core_worker (retira; volta a
    //   pôr quando o quantum acaba ou, no MLFQ, quando é interrompido pela regra 1).
    ready_queue_t   ready;

    // Fila de bloqueados.
    //   Usada por: command_worker (põe após BLOCK) e block_worker (retira).
    //   bloqueados_cond: o block_worker dorme nela enquanto a fila está vazia.
    queue_t         blocked_queue;
    pthread_mutex_t blocked_lock;
    pthread_cond_t  bloqueados_cond;

    // Memória virtual: frames, swap, estrutura de evicção, contadores e as
    // tabelas de páginas. Usada por: core_worker (handle_pages) e
    // command_worker (free_pages quando uma aplicação termina).
    frame_table_t  *frame_table;
    swap_hash_t     swap;
    pthread_mutex_t vm_lock;

    // Só de leitura depois do arranque (não precisam de lock)
    int threshold;
    int n_cores;
    int server_fd;
} sim_t;

// 1 enquanto o simulador corre; passa a 0 com Ctrl-C. É atómica porque é lida
// por todas as threads sem lock.
extern atomic_int sim_a_correr;

// Rotinas das threads (workers.c)
typedef struct {
    sim_t *sim;
    int    core;          // nº do core (só para core_worker)
} worker_arg_t;

void *core_worker(void *arg);
void *command_worker(void *arg);
void *block_worker(void *arg);

#endif // SIM_H
