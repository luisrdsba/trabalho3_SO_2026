//
// Escrita no terminal a partir de várias threads (Trabalho 3).
//
// Cada linha sai com o instante (ms desde o arranque do ossim) e o nome da
// thread que a escreveu, por exemplo:
//
//   [t=  1230 ms][CORE 1 ] pid=4242 A CORRER no CORE 1: burst de 1200 ms, ...
//
// logmsg() monta a linha inteira num buffer e escreve-a com UM só printf.
// O printf da glibc é thread-safe (usa um lock interno no stdout), por isso
// uma linha nunca fica misturada com a de outra thread.
//

#ifndef LOG_H
#define LOG_H

void log_set_thread_name(const char *name);   // chamada no início de cada thread
const char *log_thread_name(void);
long log_tid(void);                            // id da thread no Linux (como no "ps -T")
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif // LOG_H
