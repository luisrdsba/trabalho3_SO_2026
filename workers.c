//
// Rotinas das threads do simulador concorrente (Trabalho 3):
//
//   core_worker    - uma por CORE: tira um processo da ready queue e simula o
//                    seu burst nesse core (FIFO, RR ou MLFQ);
//   command_worker - aceita aplicações novas e recebe os pedidos RUN/BLOCK
//                    (era a rotina check_new_commands);
//   block_worker   - trata do fim dos bloqueios (era check_blocked_queue).
//
// Regras de sincronização seguidas em todo o ficheiro:
//   1. Cada fila tem o seu lock (command_lock, ready.lock, blocked_lock) e a
//      memória virtual tem o vm_lock.
//   2. NUNCA se segura mais do que um destes locks ao mesmo tempo. Quando um
//      processo passa de uma fila para outra, retira-se da primeira, larga-se o
//      lock e só depois se põe na segunda. Assim não pode haver espera circular,
//      logo não há deadlock (slides 126-129).
//   3. Nunca se dorme (usleep/clock_nanosleep) com um lock fechado.
//      (Exceção à regra 2: o log_lock de log.c é pedido com outros fechados,
//      mas é sempre o último e dentro dele não se pede nenhum.)
//   4. O PCB não tem lock próprio: só a thread que o tirou de uma fila mexe nele
//      ("passagem de testemunho"), até o pôr noutra fila. Exceção: a tabela de
//      páginas, que a substituição global pode alterar e só se usa com o vm_lock.
//

#define _GNU_SOURCE
#include "sim.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <time.h>

#include "log.h"
#include "msg.h"
#include "virtmem.h"

#define MAX_PEDIDOS 256

static void nomear_thread(const char *nome_log, const char *nome_ps) {
    log_set_thread_name(nome_log);
    pthread_setname_np(pthread_self(), nome_ps);   // nome que aparece no "ps -T"
}

static void enviar_msg(pcb_t *pcb, process_request_t tipo) {
    msg_t msg = {
        .pid = pcb->pid,
        .request = tipo,
        .time_ms = now_ms()
    };
    if (write(pcb->sockfd, &msg, sizeof(msg_t)) != sizeof(msg_t)) {
        // Ex.: a aplicação já fechou a ligação (o SIGPIPE é ignorado). Vai pelo
        // logmsg (e não perror) para sair no mesmo sítio e pela ordem certa.
        logmsg("pid=%d: não foi possível enviar a mensagem à aplicação (%s)",
               (int) pcb->pid, strerror(errno));
    }
}

// Põe um processo na fila de comandos (à espera da próxima instrução da aplicação)
static void command_put(sim_t *sim, pcb_t *pcb) {
    pcb->status = TASK_COMMAND;
    pthread_mutex_lock(&sim->command_lock);
    enqueue_pcb(&sim->command_queue, pcb);
    pthread_mutex_unlock(&sim->command_lock);
}

/* ================================================================== */
/* core_worker                                                         */
/* ================================================================== */

// Avança "proximo" um tick (TICKS_MS) e dorme até esse instante absoluto.
// Assim os pequenos atrasos de cada sleep não se acumulam ao longo do burst
// (com usleep(10 ms) repetido, um burst de 1200 ms demorava mais de 1200 ms).
static void esperar_tick(struct timespec *proximo) {
    proximo->tv_nsec += TICKS_MS * 1000000L;
    while (proximo->tv_nsec >= 1000000000L) {
        proximo->tv_nsec -= 1000000000L;
        proximo->tv_sec++;
    }
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, proximo, NULL) == EINTR) { }
}

/**
 * Acessos à memória do burst que entrou no CPU: para cada página virtual,
 * substitui páginas se for preciso e depois pede a página. Uma página negativa
 * é uma escrita (fica suja). Chamada com o vm_lock FECHADO.
 */
static void handle_pages(pcb_t *task, sim_t *sim) {
    frame_table_t *frame_table = sim->frame_table;
    char lista[512];
    size_t n = 0;
    lista[0] = '\0';
    for (uint32_t i = 0; i < task->requested_pages.count && n < sizeof(lista); i++)
        n += snprintf(lista + n, sizeof(lista) - n, "%s%d", i ? ", " : "", (int) task->requested_pages.ids[i]);
    logmsg("[VM] ===== pid=%d: %u acessos à memória deste burst [%s] (vm_lock obtido)",
           (int) task->pid, (unsigned) task->requested_pages.count, lista);

    for (uint32_t i = 0; i < task->requested_pages.count; i++) {
        int vpn = task->requested_pages.ids[i];
        int is_write = 0;
        if (vpn < 0) { is_write = 1; vpn = -vpn; }

        logmsg("[VM] acesso %u/%u: pid=%d vpn=%d (%s)", (unsigned) (i + 1),
               (unsigned) task->requested_pages.count, (int) task->pid,
               vpn, is_write ? "ESCRITA -> fica D=1" : "leitura");

        page_eviction(frame_table, &sim->swap, sim->threshold);
        pte_t *pte = page_request(task, frame_table, &sim->swap, vpn);
        if (!pte) continue;
        pte->present = 1;
        pte->referenced = 1;
        // last_accessed já foi posto em page_request() com o relógio lógico
        if (is_write) pte->dirty = 1;
        nru_fim_periodo(frame_table);   // só faz algo no NRU, a cada NRU_PERIODO acessos
    }
    logmsg("[VM] ===== pid=%d: fim dos acessos à memória (vm_lock libertado)", (int) task->pid);
}

// 1 se a aplicação já fechou a ligação (ex.: foi terminada a meio do burst).
// Durante um burst a aplicação não envia nada (está à espera do DONE), por isso
// espreitar o socket (MSG_PEEK) não tira dados a ninguém.
static int aplicacao_fechou(pcb_t *pcb) {
    char c;
    ssize_t r = recv(pcb->sockfd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

/** Simula o processo no core até o burst acabar ou o quantum acabar. */
static void executar(sim_t *sim, pcb_t *pcb, int core) {
    sched_algo_en algo = get_sched_algo();

    // As páginas do burst só são tratadas da primeira vez que o burst entra
    // num core (no RR/MLFQ o burst pode ser interrompido e voltar mais tarde).
    if (pcb->requested_pages.count > 0) {
        pthread_mutex_lock(&sim->vm_lock);
        handle_pages(pcb, sim);
        pthread_mutex_unlock(&sim->vm_lock);
        pcb->requested_pages.count = 0;
    }

    uint32_t quantum = sched_quantum_ms(pcb);
    char q_txt[64];
    if (quantum == QUANTUM_INFINITO) snprintf(q_txt, sizeof(q_txt), "sem quantum (FIFO, corre até ao fim)");
    else snprintf(q_txt, sizeof(q_txt), "quantum %u ms", (unsigned) quantum);
    logmsg("pid=%d A CORRER no CORE %d: burst de %u ms, já feito %u ms, %s",
           (int) pcb->pid, core, (unsigned) pcb->time_ms, (unsigned) pcb->ellapsed_time_ms, q_txt);

    // Cada iteração é um tick de TICKS_MS ms de CPU. Dorme-se SEM nenhum lock
    // fechado: os outros cores e threads continuam a trabalhar.
    struct timespec proximo;
    clock_gettime(CLOCK_MONOTONIC, &proximo);
    uint32_t corrido = 0;
    int preemptado_regra1 = 0;
    while (atomic_load(&sim_a_correr)
           && pcb->ellapsed_time_ms < pcb->time_ms
           && corrido < quantum) {
        esperar_tick(&proximo);
        if (aplicacao_fechou(pcb)) {
            // Não vale a pena ocupar o core com um processo cuja aplicação já
            // terminou: volta à fila de comandos, onde a command_worker deteta o
            // fecho da ligação e liberta a memória e o PCB.
            logmsg("pid=%d: a aplicação fechou a ligação a meio do burst -> sai do CORE %d",
                   (int) pcb->pid, core);
            command_put(sim, pcb);
            return;
        }
        pcb->ellapsed_time_ms += TICKS_MS;
        corrido += TICKS_MS;
        if (algo == ESC_MLFQ) {
            pcb->mlfq_usado_ms += TICKS_MS;
            int boost = 0;
            int ceder = mlfq_verificar_core(&sim->ready, pcb, core, &boost);
            // Regra 5: o processo subiu para o topo -> tem o quantum inteiro dessa fila
            if (boost) quantum = corrido + MLFQ_QUANTUM_MS[pcb->mlfq_prio];
            // Regra 1: se há um processo com mais prioridade à espera, este sai do core
            if (pcb->ellapsed_time_ms < pcb->time_ms && corrido < quantum && ceder) {
                preemptado_regra1 = 1;
                break;
            }
        }
    }
    if (!atomic_load(&sim_a_correr)) return;   // Ctrl-C: o simulador vai terminar

    sched_depois_de_correr(pcb, core);   // MLFQ, regra 4 (pode descer de fila)

    if (pcb->ellapsed_time_ms >= pcb->time_ms) {
        logmsg("pid=%d burst TERMINADO no CORE %d (%u ms de CPU) -> envia DONE, vai para a fila de comandos",
               (int) pcb->pid, core, (unsigned) pcb->time_ms);
        enviar_msg(pcb, PROCESS_REQUEST_DONE);   // antes de pôr na fila (depois já não é nosso)
        command_put(sim, pcb);
    } else {
        const char *motivo;
        if (preemptado_regra1)      motivo = "regra 1: há processo com mais prioridade à espera";
        else if (algo == ESC_RR)  motivo = "fim do time-slice de 500 ms";
        else                        motivo = "fim do quantum da fila";
        logmsg("pid=%d INTERROMPIDO no CORE %d após %u ms (%s); burst feito %u/%u ms",
               (int) pcb->pid, core, (unsigned) corrido, motivo,
               (unsigned) pcb->ellapsed_time_ms, (unsigned) pcb->time_ms);
        ready_put(&sim->ready, pcb, motivo);
    }
}

void *core_worker(void *arg) {
    worker_arg_t *wa = (worker_arg_t *) arg;
    sim_t *sim = wa->sim;
    int core = wa->core;

    char nome_log[16], nome_ps[16];
    snprintf(nome_log, sizeof(nome_log), "CORE %d", core);
    snprintf(nome_ps, sizeof(nome_ps), "core_worker%d", core);
    nomear_thread(nome_log, nome_ps);
    logmsg("thread core_worker %d a correr (tid=%ld)", core, log_tid());

    while (1) {
        pcb_t *pcb = ready_get(&sim->ready, core);   // dorme enquanto não houver trabalho
        if (pcb == NULL) break;                     // simulador a terminar
        executar(sim, pcb, core);
    }
    logmsg("thread core_worker %d terminou", core);
    return NULL;
}

/* ================================================================== */
/* command_worker                                                      */
/* ================================================================== */

// Aceita ligações novas (socket não bloqueante: se não houver, sai logo)
static void aceitar_aplicacoes(sim_t *sim) {
    static int32_t proximo_id = 0;   // só esta thread lhe mexe
    while (1) {
        int client_fd = accept(sim->server_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EMFILE || errno == ENFILE) perror("accept: too many fds");
            else if (errno != EAGAIN && errno != EWOULDBLOCK) perror("accept");
            return;
        }
        int flags = fcntl(client_fd, F_GETFL, 0);
        if (flags != -1 && fcntl(client_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
            perror("fcntl: set non-blocking");
        }
        int fdflags = fcntl(client_fd, F_GETFD, 0);
        if (fdflags != -1) fcntl(client_fd, F_SETFD, fdflags | FD_CLOEXEC);

        pcb_t *pcb = new_pcb(++proximo_id, client_fd, 0);
        if (!pcb) { close(client_fd); continue; }
        logmsg("nova aplicação ligada (fd=%d) -> fila de comandos", client_fd);
        command_put(sim, pcb);
    }
}

typedef struct {
    pcb_t *pcb;
    msg_t  msg;
    int    fechou;   // 1 = a aplicação fechou a ligação
} pedido_t;

// Lê os pedidos RUN/BLOCK dos processos da fila de comandos
static void tratar_pedidos(sim_t *sim) {
    pedido_t pedidos[MAX_PEDIDOS];
    int n_pedidos = 0;

    // 1) Com o command_lock fechado: só retira da fila os processos que já
    //    enviaram alguma coisa (as leituras são não bloqueantes).
    pthread_mutex_lock(&sim->command_lock);
    queue_elem_t *elem = sim->command_queue.head;
    while (elem != NULL && n_pedidos < MAX_PEDIDOS) {
        pedido_t *p = &pedidos[n_pedidos];
        ssize_t n = receive_msg(elem->pcb->sockfd, &p->msg, sizeof(msg_t));
        if (n == 0) { elem = elem->next; continue; }   // ainda não enviou nada

        if (n > 0 && p->msg.request != PROCESS_REQUEST_RUN && p->msg.request != PROCESS_REQUEST_BLOCK) {
            logmsg("mensagem inesperada da aplicação (fd=%d)", (int) elem->pcb->sockfd);
            elem = elem->next;
            continue;
        }
        p->pcb = elem->pcb;
        p->fechou = (n < 0);
        n_pedidos++;
        queue_elem_t *next = elem->next;
        remove_queue_elem(&sim->command_queue, elem);
        free(elem);
        elem = next;
    }
    pthread_mutex_unlock(&sim->command_lock);

    // 2) Já SEM o command_lock: trata cada pedido (cada fila com o seu lock)
    for (int i = 0; i < n_pedidos; i++) {
        pcb_t *pcb = pedidos[i].pcb;
        msg_t *msg = &pedidos[i].msg;

        if (pedidos[i].fechou) {
            logmsg("aplicação pid=%d terminou (fechou a ligação, fd=%d) -> liberta a memória", (int) pcb->pid, (int) pcb->sockfd);
            pthread_mutex_lock(&sim->vm_lock);       // frames e swap são partilhados
            free_pages(sim->frame_table, &sim->swap, pcb);
            pthread_mutex_unlock(&sim->vm_lock);
            free(pcb->page_table.ptes);
            close(pcb->sockfd);
            free(pcb);
            continue;
        }

        pcb->pid = msg->pid;
        pcb->time_ms = msg->time_ms;

        // O ACK é enviado ANTES de pôr o processo na fila: depois de estar na
        // ready queue, um core pode corrê-lo e enviar o DONE antes do ACK, e a
        // aplicação espera sempre ACK primeiro.
        if (msg->request == PROCESS_REQUEST_RUN) {
            pcb->ellapsed_time_ms = 0;
            pcb->status = TASK_RUNNING;
            pcb->requested_pages = msg->pages;
            enviar_msg(pcb, PROCESS_REQUEST_ACK);
            char motivo[64];
            snprintf(motivo, sizeof(motivo), "RUN recebido: burst %u ms, %u páginas",
                     (unsigned) pcb->time_ms, (unsigned) pcb->requested_pages.count);
            ready_put(&sim->ready, pcb, motivo);
        } else {   // PROCESS_REQUEST_BLOCK
            pcb->status = TASK_BLOCKED;
            pcb->block_end_ms = now_ms() + pcb->time_ms;
            enviar_msg(pcb, PROCESS_REQUEST_ACK);
            logmsg("pid=%d BLOCK recebido: bloqueado %u ms -> fila de bloqueados",
                   (int) pcb->pid, (unsigned) pcb->time_ms);
            pthread_mutex_lock(&sim->blocked_lock);
            enqueue_pcb(&sim->blocked_queue, pcb);
            pthread_cond_signal(&sim->bloqueados_cond);   // acorda o block_worker
            pthread_mutex_unlock(&sim->blocked_lock);
        }
    }
}

void *command_worker(void *arg) {
    sim_t *sim = ((worker_arg_t *) arg)->sim;
    nomear_thread("CMD", "command_worker");
    logmsg("thread command_worker a correr (tid=%ld)", log_tid());

    // Os sockets são não bloqueantes: a thread verifica-os de TICKS_MS em
    // TICKS_MS (polling). Ver RELATORIO.md (alternativa: poll()/select()).
    while (atomic_load(&sim_a_correr)) {
        aceitar_aplicacoes(sim);
        tratar_pedidos(sim);
        usleep(TICKS_MS * 1000);
    }
    logmsg("thread command_worker terminou");
    return NULL;
}

/* ================================================================== */
/* block_worker                                                        */
/* ================================================================== */

void *block_worker(void *arg) {
    sim_t *sim = ((worker_arg_t *) arg)->sim;
    nomear_thread("BLOCK", "block_worker");
    logmsg("thread block_worker a correr (tid=%ld)", log_tid());

    while (1) {
        pcb_t *acabaram[MAX_PEDIDOS];
        int n = 0;

        pthread_mutex_lock(&sim->blocked_lock);
        // Sem processos bloqueados não há nada para contar: dorme na variável
        // de condição até o command_worker pôr um processo na fila ("while":
        // semântica Mesa).
        while (atomic_load(&sim_a_correr) && sim->blocked_queue.size == 0) {
            pthread_cond_wait(&sim->bloqueados_cond, &sim->blocked_lock);
        }
        if (!atomic_load(&sim_a_correr)) {
            pthread_mutex_unlock(&sim->blocked_lock);
            break;
        }
        // Retira os processos cujo bloqueio já acabou
        uint32_t agora = now_ms();
        queue_elem_t *elem = sim->blocked_queue.head;
        while (elem != NULL && n < MAX_PEDIDOS) {
            queue_elem_t *next = elem->next;
            if (agora >= elem->pcb->block_end_ms) {
                acabaram[n++] = elem->pcb;
                remove_queue_elem(&sim->blocked_queue, elem);
                free(elem);
            }
            elem = next;
        }
        pthread_mutex_unlock(&sim->blocked_lock);

        // Já sem o blocked_lock: avisa as aplicações e passa-as para a fila de comandos
        for (int i = 0; i < n; i++) {
            logmsg("pid=%d fim do bloqueio (%u ms) -> envia DONE, vai para a fila de comandos",
                   (int) acabaram[i]->pid, (unsigned) acabaram[i]->time_ms);
            enviar_msg(acabaram[i], PROCESS_REQUEST_DONE);
            command_put(sim, acabaram[i]);
        }
        usleep(TICKS_MS * 1000);
    }
    logmsg("thread block_worker terminou");
    return NULL;
}
