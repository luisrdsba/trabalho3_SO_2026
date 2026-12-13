#include "scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   // strcasecmp
#include <unistd.h>

#include "log.h"
#include "msg.h"
#include "sim.h"

/* Nomes dos escalonadores, pela ordem do enum sched_algo_en. */
static const char *SCHED_NAMES[] = { "FIFO", "RR", "MLFQ", NULL };
static sched_algo_en sched_algo = ESC_FIFO;   // só é escrito no arranque

// MLFQ: quantum de cada fila. Índice = prioridade: Q0 (mínima) = 400 ms,
// Q1 = 200 ms, Q2 (máxima) = 100 ms.
const uint32_t MLFQ_QUANTUM_MS[MLFQ_NIVEIS] = { 400, 200, 100 };
#define MLFQ_TOPO (MLFQ_NIVEIS - 1)

int set_sched_algo(const char *name) {
    for (int i = 0; SCHED_NAMES[i] != NULL; i++) {
        if (strcasecmp(SCHED_NAMES[i], name) == 0) {
            sched_algo = (sched_algo_en) i;
            return sched_algo;
        }
    }
    return -1;
}

const char *get_sched_algo_str(void) {
    return SCHED_NAMES[sched_algo];
}

sched_algo_en get_sched_algo(void) {
    return sched_algo;
}

/* ------------------------------------------------------------------ */
/* Ready queue                                                         */
/* Todas as funções static "_locked" assumem que o rq->lock está fechado. */
/* ------------------------------------------------------------------ */

void ready_init(ready_queue_t *rq, int n_cores) {
    memset(rq->q, 0, sizeof(rq->q));
    pthread_mutex_init(&rq->lock, NULL);
    pthread_cond_init(&rq->nao_vazia, NULL);
    rq->ultimo_boost_ms = 0;
    rq->n_boosts = 0;
    rq->n_cores = n_cores;
    for (int c = 0; c < MAX_CORES; c++) rq->prio_core[c] = -1;
}

static int vazia_locked(ready_queue_t *rq) {
    for (int p = 0; p < MLFQ_NIVEIS; p++)
        if (rq->q[p].size > 0) return 0;
    return 1;
}

// Escreve o conteúdo da ready queue em texto, ex: "[101 102]" ou
// "Q2=[101] Q1=[] Q0=[102]"
static void descreve_locked(ready_queue_t *rq, char *buf, size_t len) {
    size_t n = 0;
    buf[0] = '\0';
    int pmax = (sched_algo == ESC_MLFQ) ? MLFQ_TOPO : 0;   // FIFO/RR: só a fila 0
    for (int p = pmax; p >= 0 && n < len; p--) {
        if (sched_algo == ESC_MLFQ)
            n += snprintf(buf + n, len - n, "%sQ%d=[", (p == pmax) ? "" : " ", p);
        else
            n += snprintf(buf + n, len - n, "[");
        for (queue_elem_t *e = rq->q[p].head; e != NULL && n < len; e = e->next)
            n += snprintf(buf + n, len - n, "%s%d", (e == rq->q[p].head) ? "" : " ", (int) e->pcb->pid);
        if (n < len) n += snprintf(buf + n, len - n, "]");
    }
}

// MLFQ, regra 5 (priority boost): de MLFQ_BOOST_MS em MLFQ_BOOST_MS, todos os
// processos voltam para a fila de prioridade máxima.
//  - os que estão na ready queue sobem já;
//  - os que estão a correr, bloqueados ou à espera de comando sobem quando
//    voltarem a entrar na ready queue (boost_visto != n_boosts, ver ready_put).
static void mlfq_boost_locked(ready_queue_t *rq) {
    if (sched_algo != ESC_MLFQ) return;
    uint32_t agora = now_ms();
    if (agora - rq->ultimo_boost_ms < MLFQ_BOOST_MS) return;

    rq->ultimo_boost_ms = agora;
    rq->n_boosts++;
    for (int p = MLFQ_TOPO - 1; p >= 0; p--) {
        pcb_t *pcb;
        while ((pcb = dequeue_pcb(&rq->q[p])) != NULL)
            enqueue_pcb(&rq->q[MLFQ_TOPO], pcb);
    }
    for (queue_elem_t *e = rq->q[MLFQ_TOPO].head; e != NULL; e = e->next) {
        e->pcb->mlfq_prio = MLFQ_TOPO;
        e->pcb->mlfq_usado_ms = 0;
        e->pcb->boost_visto = rq->n_boosts;
    }
    char estado[512];
    descreve_locked(rq, estado, sizeof(estado));
    logmsg("[MLFQ] BOOST n.º %u (regra 5): todos os processos voltam para Q%d | ready: %s",
           (unsigned) rq->n_boosts, MLFQ_TOPO, estado);
}

void ready_put(ready_queue_t *rq, pcb_t *pcb, const char *motivo) {
    pthread_mutex_lock(&rq->lock);

    int p = 0;
    if (sched_algo == ESC_MLFQ) {
        mlfq_boost_locked(rq);
        if (pcb->mlfq_prio < 0) {
            // Regra 3: um processo novo entra na fila de prioridade máxima
            pcb->mlfq_prio = MLFQ_TOPO;
            pcb->mlfq_usado_ms = 0;
            pcb->boost_visto = rq->n_boosts;
            logmsg("[MLFQ] pid=%d é novo -> entra em Q%d (regra 3)", (int) pcb->pid, MLFQ_TOPO);
        } else if (pcb->boost_visto != rq->n_boosts) {
            // Houve um boost enquanto o processo não estava na ready queue
            pcb->mlfq_prio = MLFQ_TOPO;
            pcb->mlfq_usado_ms = 0;
            pcb->boost_visto = rq->n_boosts;
            logmsg("[MLFQ] pid=%d apanha o boost (regra 5) -> volta para Q%d", (int) pcb->pid, MLFQ_TOPO);
        }
        p = pcb->mlfq_prio;
    }
    enqueue_pcb(&rq->q[p], pcb);

    char estado[512];
    descreve_locked(rq, estado, sizeof(estado));
    if (sched_algo == ESC_MLFQ)
        logmsg("pid=%d -> ready queue Q%d (%s) | ready: %s", (int) pcb->pid, p, motivo, estado);
    else
        logmsg("pid=%d -> fim da ready queue (%s) | ready: %s", (int) pcb->pid, motivo, estado);

    // Há (pelo menos) mais um processo pronto: acorda UM core que esteja à espera.
    // signal e não broadcast: só entrou 1 processo, só 1 core o pode correr.
    pthread_cond_signal(&rq->nao_vazia);
    pthread_mutex_unlock(&rq->lock);
}

pcb_t *ready_get(ready_queue_t *rq, int core) {
    pthread_mutex_lock(&rq->lock);
    rq->prio_core[core] = -1;   // este core está livre (MLFQ, regra 1 com vários cores)

    // Espera (sem gastar CPU) até haver um processo pronto ou o simulador terminar.
    // "while" e não "if": quando acorda, outro core pode já ter levado o
    // processo (semântica Mesa, slide 76) -> volta a testar a condição.
    while (atomic_load(&sim_a_correr) && vazia_locked(rq)) {
        pthread_cond_wait(&rq->nao_vazia, &rq->lock);
    }
    if (!atomic_load(&sim_a_correr)) {
        pthread_mutex_unlock(&rq->lock);
        return NULL;
    }

    mlfq_boost_locked(rq);

    // Decisão de escalonamento: que processo corre a seguir neste core
    char antes[512];
    descreve_locked(rq, antes, sizeof(antes));
    pcb_t *pcb = NULL;
    if (sched_algo == ESC_MLFQ) {
        // Regras 1 e 2: a fila de maior prioridade não vazia; dentro dela, o primeiro (RR)
        for (int p = MLFQ_TOPO; p >= 0 && pcb == NULL; p--) {
            pcb = dequeue_pcb(&rq->q[p]);
            if (pcb) rq->prio_core[core] = p;
            if (pcb)
                logmsg("ESCOLHA MLFQ: pid=%d (primeiro da fila não vazia de maior prioridade, Q%d; "
                       "quantum %u ms, já gastou %u) para o CORE %d | ready antes: %s",
                       (int) pcb->pid, p, (unsigned) MLFQ_QUANTUM_MS[p],
                       (unsigned) pcb->mlfq_usado_ms, core, antes);
        }
    } else {
        pcb = dequeue_pcb(&rq->q[0]);
        logmsg("ESCOLHA %s: pid=%d (o primeiro da ready queue) para o CORE %d | ready antes: %s",
               get_sched_algo_str(), (int) pcb->pid, core, antes);
    }

    pthread_mutex_unlock(&rq->lock);
    return pcb;
}

void ready_acordar_todos(ready_queue_t *rq) {
    pthread_mutex_lock(&rq->lock);
    pthread_cond_broadcast(&rq->nao_vazia);   // todos os cores têm de acordar para terminar
    pthread_mutex_unlock(&rq->lock);
}

/*
 * MLFQ: chamada pelo core a cada tick, para o processo que está a correr.
 *  - Regra 5: se houve um boost, o processo que está a correr também sobe para
 *    o topo (e o tempo gasto na fila recomeça). *boost fica a 1 nesse caso.
 *  - Regra 1: devolve 1 se este core deve ceder o lugar a um processo de maior
 *    prioridade que está à espera. Com vários cores, só cede se não houver outro
 *    core que deva ceder primeiro: um core livre (vai buscar o processo sozinho)
 *    ou um core a correr um processo de prioridade mais baixa (em empate, o core
 *    de número mais baixo). Assim, um processo que chega provoca no máximo uma
 *    interrupção, e é a do processo de menor prioridade.
 */
int mlfq_verificar_core(ready_queue_t *rq, pcb_t *pcb, int core, int *boost) {
    pthread_mutex_lock(&rq->lock);
    mlfq_boost_locked(rq);

    *boost = 0;
    if (pcb->boost_visto != rq->n_boosts) {
        pcb->mlfq_prio = MLFQ_TOPO;
        pcb->mlfq_usado_ms = 0;
        pcb->boost_visto = rq->n_boosts;
        rq->prio_core[core] = MLFQ_TOPO;
        *boost = 1;
        logmsg("[MLFQ] pid=%d (a correr no CORE %d) apanha o boost (regra 5) -> Q%d",
               (int) pcb->pid, core, MLFQ_TOPO);
    }

    int prio = pcb->mlfq_prio;
    int a_espera = 0;   // processos prontos com mais prioridade do que o meu
    for (int p = MLFQ_TOPO; p > prio; p--) a_espera += rq->q[p].size;
    int antes = 0;      // outros cores que devem ceder (ou receber) primeiro
    for (int c = 0; c < rq->n_cores; c++)
        if (c != core && (rq->prio_core[c] < prio || (rq->prio_core[c] == prio && c < core)))
            antes++;

    pthread_mutex_unlock(&rq->lock);
    return a_espera > antes;
}

/* ------------------------------------------------------------------ */
/* Política: quanto tempo corre e o que acontece depois               */
/* ------------------------------------------------------------------ */

uint32_t sched_quantum_ms(const pcb_t *pcb) {
    switch (sched_algo) {
        case ESC_FIFO: return QUANTUM_INFINITO;   // não preemptivo
        case ESC_RR:   return TIME_SLICE_MS;
        case ESC_MLFQ: {
            uint32_t q = MLFQ_QUANTUM_MS[pcb->mlfq_prio];
            // Regra 4: o que já gastou nesta fila conta (mesmo com E/S pelo meio)
            return (pcb->mlfq_usado_ms < q) ? q - pcb->mlfq_usado_ms : TICKS_MS;
        }
    }
    return QUANTUM_INFINITO;
}

// MLFQ, regra 4: quando um processo gasta o quantum da sua fila (somando o
// tempo de todos os bursts, mesmo que tenha feito E/S pelo meio), desce uma fila.
void sched_depois_de_correr(pcb_t *pcb, int core) {
    if (sched_algo != ESC_MLFQ) return;
    uint32_t q = MLFQ_QUANTUM_MS[pcb->mlfq_prio];
    if (pcb->mlfq_usado_ms >= q) {
        if (pcb->mlfq_prio > 0) {
            logmsg("[MLFQ] pid=%d gastou o quantum de Q%d (%u ms) -> desce para Q%d (regra 4)",
                   (int) pcb->pid, pcb->mlfq_prio, (unsigned) q, pcb->mlfq_prio - 1);
            pcb->mlfq_prio--;
        } else {
            logmsg("[MLFQ] pid=%d gastou o quantum de Q0 (%u ms) -> fica em Q0 (já é a mais baixa)",
                   (int) pcb->pid, (unsigned) q);
        }
        pcb->mlfq_usado_ms = 0;
    }
}
