#ifndef SCHEDULER_H
#define SCHEDULER_H

#include <pthread.h>
#include <stdint.h>

#include "queue.h"

// RR: duração do time-slice (quantum).
#define TIME_SLICE_MS 500

// MLFQ (slides de escalonamento / OSTEP cap. 8): 3 filas, Q2 = prioridade máxima, Q0 = mínima.
// Quanto mais baixa a prioridade, maior o quantum (como nos slides: Q2 < Q1 < Q0).
#define MLFQ_NIVEIS   3
#define MLFQ_BOOST_MS 2000    // regra 5: de 2 em 2 s todos voltam para Q2
extern const uint32_t MLFQ_QUANTUM_MS[MLFQ_NIVEIS];   // índice = prioridade

// FIFO: um burst nunca é interrompido
#define QUANTUM_INFINITO UINT32_MAX

#define MAX_CORES 16   // máximo de --cores

// Nota: os nomes começam por ESC_ (escalonador) e não por SCHED_ porque
// SCHED_FIFO e SCHED_RR já existem no Linux (<sched.h>, incluído pelo pthread.h).
typedef enum {
    ESC_FIFO = 0,
    ESC_RR,
    ESC_MLFQ,
} sched_algo_en;

int  set_sched_algo(const char *name);   // -1 se o nome for inválido
const char *get_sched_algo_str(void);
sched_algo_en get_sched_algo(void);

/*
 * Ready queue partilhada por todas as threads.
 *   - FIFO e RR usam só a fila q[0];
 *   - MLFQ usa uma fila por prioridade (q[2] = Q2 = prioridade máxima).
 * Sincronização:
 *   - lock      : exclusão mútua no acesso às filas (e aos dados do boost);
 *   - nao_vazia : variável de condição onde os core_worker dormem enquanto não
 *                 há processos prontos (assinalada em ready_put).
 */
typedef struct {
    queue_t q[MLFQ_NIVEIS];
    pthread_mutex_t lock;
    pthread_cond_t  nao_vazia;
    uint32_t ultimo_boost_ms;   // MLFQ, regra 5
    uint32_t n_boosts;          // nº de boosts feitos até agora
    int n_cores;
    int prio_core[MAX_CORES];   // MLFQ: prioridade do processo que cada core corre (-1 = core livre)
} ready_queue_t;

void   ready_init(ready_queue_t *rq, int n_cores);
void   ready_put(ready_queue_t *rq, pcb_t *pcb, const char *motivo);
pcb_t *ready_get(ready_queue_t *rq, int core);       // bloqueia; devolve NULL no fim
void   ready_acordar_todos(ready_queue_t *rq);       // usado no fim do programa
int    mlfq_verificar_core(ready_queue_t *rq, pcb_t *pcb, int core, int *boost);   // MLFQ, regras 1 e 5

uint32_t sched_quantum_ms(const pcb_t *pcb);         // quanto tempo pode correr agora
void     sched_depois_de_correr(pcb_t *pcb, int core);   // MLFQ, regra 4

#endif //SCHEDULER_H
