#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <stdlib.h>
#include <errno.h>
#include <pthread.h>

#include "scheduler.h"
#include "virtmem.h"
#include "msg.h"
#include "queue.h"
#include "sim.h"
#include "log.h"


// 1 enquanto o simulador corre (ver sim.h)
atomic_int sim_a_correr = 1;

int parse_uint_arg(const char *name, const char *val, int min, int *out) {
    char *endptr;
    errno = 0;
    long v = strtol(val, &endptr, 10);
    if (errno != 0 || *endptr != '\0' || v < min) {
        fprintf(stderr, "Error: invalid number for %s: %s\n", name, val);
        return -1;
    }
    *out = (int)v;
    return 0;
}

int parse_args(int argc, char *argv[], int *vpages, int *pframes, int *threshold, int *seed, int *cores) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cores") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--cores", argv[++i], 1, cores) < 0) return -1;
            if (*cores > MAX_CORES) {
                fprintf(stderr, "Erro: --cores no máximo %d\n", MAX_CORES);
                return -1;
            }
        } else if (strcmp(argv[i], "--seed") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--seed", argv[++i], 0, seed) < 0) return -1;
        } else if (strcmp(argv[i], "--vpages") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--vpages", argv[++i], 1, vpages) < 0) return -1;
        } else if (strcmp(argv[i], "--pframes") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--pframes", argv[++i], 1, pframes) < 0) return -1;
        } else if (strcmp(argv[i], "--threshold") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--threshold", argv[++i], 0, threshold) < 0) return -1;
        } else if (strcmp(argv[i], "--vm") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --vm requires a name [FIFO, RANDOM, LRU, NRU, CLOCK]\n");
                return -1;
            }
            if (set_eviction_algo(argv[++i]) < 0) {          // B12
                fprintf(stderr, "Error: invalid / unimplemented eviction algo: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "--sched") == 0) {
            if (i + 1 >= argc || set_sched_algo(argv[++i]) < 0) {
                fprintf(stderr, "Erro: --sched requer FIFO, RR ou MLFQ\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--cores N] [--sched FIFO|RR|MLFQ] [--vm FIFO|RANDOM|LRU|NRU|CLOCK] "
                   "[--vpages N] [--pframes N] [--threshold N] [--seed N]\n", argv[0]);
            return 1;
        } else {
            fprintf(stderr, "Unknown option: %s\nTry --help\n", argv[i]);
            return -1;
        }
    }
    return 0;
}

int main(int argc, char *argv[]) {
    int num_vpages = 16;
    int num_pframes = 10;
    int min_pages_threshold = 3;
    int seed = -1;                  // -1 = sem --seed: fica o srand(time(NULL))
    int n_cores = 1;

    // No terminal: sem buffer, cada linha aparece logo.
    // Num ficheiro (ex: combinacoes.sh): buffer grande, para que escrever o log
    // não atrase a simulação (escrever linha a linha numa pasta partilhada com o
    // Windows é lento). Com Ctrl-C a main termina normalmente, e o buffer é
    // escrito no fim (exit).
    if (isatty(STDOUT_FILENO)) setvbuf(stdout, NULL, _IONBF, 0);
    else                       setvbuf(stdout, NULL, _IOFBF, 1 << 20);

    int res = parse_args(argc, argv, &num_vpages, &num_pframes, &min_pages_threshold, &seed, &n_cores);
    if (res > 0) return EXIT_SUCCESS;
    if (res < 0) return EXIT_FAILURE;

    // Escrever num socket de uma aplicação que já fechou não pode matar o ossim
    signal(SIGPIPE, SIG_IGN);

    // Ctrl-C (SIGINT) e SIGTERM ficam bloqueados em TODAS as threads (as threads
    // criadas herdam esta máscara). Só a thread main os recebe, com sigwait().
    sigset_t sinais;
    sigemptyset(&sinais);
    sigaddset(&sinais, SIGINT);
    sigaddset(&sinais, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sinais, NULL);

    printf("OSSIM: cores=%d, scheduler=%s, eviction=%s, vpages=%d, pframes=%d, threshold=%d\n",
           n_cores, get_sched_algo_str(), get_eviction_algo_str(), num_vpages, num_pframes, min_pages_threshold);
    if (get_sched_algo() == ESC_RR)
        printf("RR: time-slice = %d ms\n", TIME_SLICE_MS);
    if (get_sched_algo() == ESC_MLFQ) {
        printf("MLFQ: %d filas, quantum", MLFQ_NIVEIS);
        for (int p = MLFQ_NIVEIS - 1; p >= 0; p--)
            printf(" Q%d=%u ms", p, (unsigned) MLFQ_QUANTUM_MS[p]);
        printf(", boost a cada %d ms\n", MLFQ_BOOST_MS);
    }

    // ---- Estado partilhado: filas, locks, variáveis de condição, memória ----
    static sim_t sim;   // static: fica fora do stack do main (é grande)
    memset(&sim, 0, sizeof(sim));
    pthread_mutex_init(&sim.command_lock, NULL);
    pthread_mutex_init(&sim.blocked_lock, NULL);
    pthread_cond_init(&sim.bloqueados_cond, NULL);
    pthread_mutex_init(&sim.vm_lock, NULL);
    ready_init(&sim.ready, n_cores);
    sim.threshold = min_pages_threshold;
    sim.n_cores = n_cores;

    sim.frame_table = create_frame_table(num_pframes);
    if (sim.frame_table == NULL) {                       // B14
        fprintf(stderr, "Failed to create frame table\n");
        return EXIT_FAILURE;
    }
    // Tem de vir depois de create_frame_table(): init_eviction_arr() faz
    // srand(time(NULL)), que apagaria a seed.
    if (seed >= 0) {
        srand((unsigned)seed);
        printf("RANDOM: seed=%d (sequência de sorteios reprodutível; com várias aplicações/cores,\n"
               "        a ordem dos acessos à memória não é determinística)\n", seed);
    }

    sim.server_fd = setup_server_socket(SOCKET_PATH);
    if (sim.server_fd < 0) {
        fprintf(stderr, "Failed to set up server socket\n");
        return EXIT_FAILURE;
    }
    printf("Scheduler server listening on %s...\n", SOCKET_PATH);
    reset_time();

    // ---- Lançamento das threads ----
    // 1 command_worker + 1 block_worker + n_cores core_worker.
    // Cada thread recebe um worker_arg_t com o apontador para o estado
    // partilhado e (no caso dos cores) o número do core.
    pthread_t t_command, t_block, t_core[MAX_CORES];
    static worker_arg_t arg_cmd, arg_block, arg_core[MAX_CORES];

    log_set_thread_name("MAIN");
    logmsg("main (tid=%ld) vai lançar %d threads: command_worker, block_worker e %d core_worker",
           log_tid(), n_cores + 2, n_cores);

    arg_cmd = (worker_arg_t){ .sim = &sim, .core = -1 };
    if (pthread_create(&t_command, NULL, command_worker, &arg_cmd) != 0) {
        perror("pthread_create command_worker");
        return EXIT_FAILURE;
    }
    arg_block = (worker_arg_t){ .sim = &sim, .core = -1 };
    if (pthread_create(&t_block, NULL, block_worker, &arg_block) != 0) {
        perror("pthread_create block_worker");
        return EXIT_FAILURE;
    }
    for (int c = 0; c < n_cores; c++) {
        arg_core[c] = (worker_arg_t){ .sim = &sim, .core = c };
        if (pthread_create(&t_core[c], NULL, core_worker, &arg_core[c]) != 0) {
            perror("pthread_create core_worker");
            return EXIT_FAILURE;
        }
    }
    logmsg("main: threads lançadas; ver com:  ps -T -p %d", (int) getpid());

    // ---- A main fica à espera do Ctrl-C (sem gastar CPU) ----
    int sig = 0;
    sigwait(&sinais, &sig);
    logmsg("main: recebido o sinal %d (Ctrl-C) -> a terminar as threads", sig);
    // Um segundo Ctrl-C (se o fim alguma vez encravar) já termina o processo de imediato
    pthread_sigmask(SIG_UNBLOCK, &sinais, NULL);

    // Avisa todas as threads e acorda as que estão a dormir em variáveis de condição
    atomic_store(&sim_a_correr, 0);
    ready_acordar_todos(&sim.ready);
    pthread_mutex_lock(&sim.blocked_lock);
    pthread_cond_broadcast(&sim.bloqueados_cond);
    pthread_mutex_unlock(&sim.blocked_lock);

    // Espera que todas terminem
    pthread_join(t_command, NULL);
    pthread_join(t_block, NULL);
    for (int c = 0; c < n_cores; c++) pthread_join(t_core[c], NULL);
    logmsg("main: todas as threads terminaram (join)");

    printf("[Scheduler] Cleaning up and shutting down...\n");
    close(sim.server_fd);
    unlink(SOCKET_PATH);
    destroy_swap(&sim.swap);
    printf("[Scheduler] Shutdown complete.\n");
    return 0;
}
