#define _GNU_SOURCE
#include "log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>

#include "queue.h"   // now_ms()

// Nome da thread atual. "__thread" = cada thread tem a sua cópia desta
// variável (thread-local), por isso não precisa de lock.
static __thread char thread_name[16] = "MAIN";

// Garante que as linhas saem pela ordem dos instantes: o instante é lido e a
// linha é escrita com este lock fechado. É sempre o ÚLTIMO lock a ser obtido
// (dentro dele não se pede nenhum outro), por isso não pode causar deadlock.
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

void log_set_thread_name(const char *name) {
    strncpy(thread_name, name, sizeof(thread_name) - 1);
    thread_name[sizeof(thread_name) - 1] = '\0';
}

const char *log_thread_name(void) {
    return thread_name;
}

long log_tid(void) {
    return (long) syscall(SYS_gettid);
}

void logmsg(const char *fmt, ...) {
    char texto[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(texto, sizeof(texto), fmt, ap);
    va_end(ap);

    // Tira o '\n' final (se houver) para o pôr sempre no fim da linha
    size_t n = strlen(texto);
    if (n > 0 && texto[n - 1] == '\n') texto[n - 1] = '\0';

    pthread_mutex_lock(&log_lock);
    printf("[t=%6u ms][%-7s] %s\n", (unsigned) now_ms(), thread_name, texto);
    pthread_mutex_unlock(&log_lock);
}
