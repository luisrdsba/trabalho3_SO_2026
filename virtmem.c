//
// Subsistema de memória virtual.
//
// Trabalho 3: estas funções são chamadas por várias threads (os core_worker e
// o command_worker), mas SEMPRE com o vm_lock fechado (ver workers.c). Por isso
// as variáveis globais deste ficheiro (contadores, relógio lógico, frames,
// swap) nunca são acedidas por duas threads ao mesmo tempo.
// Os printf deste ficheiro passam pela logmsg(), que acrescenta o instante e o
// nome da thread (ex: [CORE 1]) a cada linha.
//

#include "virtmem_types.h"
#include "virtmem.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>   // strcasecmp
#include <time.h>

#include "queue.h"
#include "log.h"
#define printf logmsg   // cada linha sai com [t=..][thread]

/* Nomes dos algoritmos, pela mesma ordem do enum eviction_algo_en (virtmem.h). */
const char* eviction_algo_str[] = { "FIFO", "RANDOM", "LRU", "NRU", "CLOCK", NULL };

static eviction_algo_en eviction_algo = FIFO;

static int npageacc = 0;
static int npagefaults = 0;
static int nswapin = 0;
static int nswapout = 0;

/* Relógio lógico: avança 1 em cada acesso válido. É o "timestamp registado em
 * cada acesso" do LRU (slide 114). Não se usa now_ms() porque todas as páginas
 * de um burst são tratadas no mesmo tick e ficariam com o mesmo valor (empates).
 * Também conta os acessos para os períodos do NRU. */
static uint32_t relogio_logico = 0;

int set_eviction_algo(const char *ev_str) {
    for (int i = 0; eviction_algo_str[i] != NULL; i++) {
        if (strcasecmp(eviction_algo_str[i], ev_str) == 0) {
            eviction_algo = (eviction_algo_en) i;
            return eviction_algo;
        }
    }
    return -1;
}

const char *get_eviction_algo_str(void) {
    return eviction_algo_str[eviction_algo];
}

/* ------------------------------------------------------------------ */
/* printf's de demonstração (tarefa 4)                               */
/* Todas as linhas começam por "[VM]" para se poderem filtrar no log: */
/*     grep "\[VM\]" ossim-*.log                                      */
/* ------------------------------------------------------------------ */

/**
 * Mostra as frames ocupadas pela ordem da estrutura de evicção, com a
 * informação que cada algoritmo usa para escolher a vítima:
 *   FIFO  -> a ordem (posição 0 = a que entrou há mais tempo)
 *   LRU   -> last_accessed (o mais pequeno = acedida há mais tempo)
 *   NRU   -> bit R (referenced) e períodos sem acesso
 *   CLOCK -> use bit e posição do ponteiro
 *   D (dirty) indica se a vítima vai ter de ser escrita em swap.
 * O R vem da PTE e o use do array; são sempre iguais (ver limpa_bit_r()).
 */
static void print_eviction_state(frame_table_t *ft) {
    array_t *arr = &ft->eviction_order;
    // 'top' é o índice do último elemento válido (-1 = vazio), logo há top+1 elementos
    printf("[VM]   Frames ocupadas (%d), pela ordem da estrutura de evicção:\n", arr->top + 1);
    for (int i = 0; i <= arr->top; i++) {
        uint32_t pfn = arr->ids[i].pfn;
        frame_desc_t *fd = &ft->frames[pfn];
        pte_t *pte = fd->pte;
        char extra[64] = "";
        if (eviction_algo == NRU)
            snprintf(extra, sizeof(extra), " períodos_sem_acesso=%u", (unsigned)arr->ids[i].periodos_sem_acesso);
        // Uma linha = um só printf (com várias threads, as linhas não se misturam)
        printf("[VM]     [%2d] pfn=%2u pid=%d vpn=%2u | R=%d D=%d use=%d last_accessed=%u%s%s\n",
               i, (unsigned)pfn, (int)fd->pid, (unsigned)fd->vpn,
               pte ? (int)pte->referenced : -1,
               pte ? (int)pte->dirty : -1,
               (int)arr->ids[i].use_bit,
               (unsigned)arr->ids[i].last_accessed,          // o valor que o LRU usa
               extra,
               (eviction_algo == CLOCK && i == arr->last_index) ? "   <- ponteiro (CLOCK)" : "");
    }
}

/* ------------------------------------------------------------------ */
/* Criação de estruturas                                              */
/* ------------------------------------------------------------------ */

frame_table_t *create_frame_table(int num_pframes) {
    if (num_pframes <= 0) {
        printf("create_frame_table: invalid num_pframes=%d\n", num_pframes);
        return NULL;
    }

    frame_table_t *ft = malloc(sizeof(frame_table_t));
    if (!ft) {
        printf("Cannot allocate memory for frame table\n");
        return NULL;
    }

    ft->frames = calloc((size_t)num_pframes, sizeof(frame_desc_t));
    if (!ft->frames) {
        printf("Cannot allocate memory for frame descriptors\n");
        free(ft);
        return NULL;
    }
    ft->num_pframes = num_pframes;

    if (init_free_stack(&ft->free_stack, num_pframes) < 0) {
        free(ft->frames);
        free(ft);
        return NULL;
    }
    if (init_eviction_arr(&ft->eviction_order, num_pframes) < 0) {
        printf("Cannot allocate memory for eviction order\n");
        free(ft->free_stack.ids);
        free(ft->frames);
        free(ft);
        return NULL;
    }
    return ft;
}

int create_page_table(page_table_t *pt, int num_vpages) {
    if (pt == NULL || num_vpages <= 0) {
        printf("Invalid page table\n");
        return -1;
    }
    pt->ptes = malloc((size_t)num_vpages * sizeof(pte_t));
    if (pt->ptes == NULL) {
        printf("Cannot allocate memory for page table\n");
        return -1;
    }
    pt->nvalid = num_vpages;
    for (int i = 0; i < num_vpages; ++i) {
        pt->ptes[i].pfn = INVALID_PFN;
        pt->ptes[i].present = 0;
        pt->ptes[i].referenced = 0;
        pt->ptes[i].dirty = 0;
        pt->ptes[i].last_accessed = 0;
    }
    return 0;
}

int is_active(pte_t *page) {
    return page != NULL && page->present;
}

int is_valid(pte_t *page) {
    return page != NULL && page->pfn != INVALID_PFN;
}

pte_t *find_page(page_table_t *pt, int32_t vpn) {
    // ptes tem nvalid posições (0..nvalid-1): vpn == nvalid já está fora do array
    if (pt == NULL || vpn < 0 || (uint32_t)vpn >= pt->nvalid) {
        return NULL;
    }
    return &pt->ptes[vpn];
}

/* ------------------------------------------------------------------ */
/* Pilha de frames livres                                            */
/* ------------------------------------------------------------------ */

int init_free_stack(free_stack_t *stack, int num_pframes) {
    if (stack == NULL || num_pframes <= 0) {
        printf("Invalid free stack\n");
        return -1;
    }
    stack->ids = malloc((size_t)num_pframes * sizeof(uint32_t));
    if (stack->ids == NULL) {
        printf("Cannot allocate memory for free stack\n");
        return -1;
    }
    stack->top = num_pframes - 1;
    stack->max_size = num_pframes;
    for (int i = 0; i < num_pframes; ++i) stack->ids[i] = i;
    return 0;
}

int push_free_frame(free_stack_t *stack, int pfn) {
    if (stack == NULL || pfn < 0 || stack->top >= (stack->max_size - 1)) {
        return 0;
    }
    stack->ids[++(stack->top)] = (uint32_t)pfn;
    return 1;
}

// FIFO na prática: devolve o elemento mais antigo (fundo) e faz shift.
int pop_free_frame(free_stack_t *stack) {
    if (stack == NULL || stack->top < 0) return INVALID_PFN;
    int pfn = stack->ids[0];
    for (int i = 1; i <= stack->top; ++i) stack->ids[i - 1] = stack->ids[i];
    stack->top--;
    return pfn;
}

/* ------------------------------------------------------------------ */
/* Swap (backing store)                                              */
/* ------------------------------------------------------------------ */

int swap_out(swap_hash_t *swap, frame_desc_t *fd) {
    pte_t *pte = fd->pte;
    uint64_t page_key = (((uint64_t)fd->pid) << 32) | ((uint64_t)fd->vpn);

    // B4: se a página já lá está (foi swap-in sem apagar), atualiza no lugar.
    swapped_page_t *existing = NULL;
    HASH_FIND(hh, swap->pages, &page_key, sizeof(uint64_t), existing);
    if (existing) {
        existing->dirty = pte->dirty;
        existing->last_accessed = pte->last_accessed;
        nswapout++;
        return 0;
    }

    swapped_page_t *swapped_page = malloc(sizeof(swapped_page_t));
    if (!swapped_page) {
        printf("Cannot allocate memory for swapped page\n");
        return -1;
    }
    swapped_page->page_id = page_key;
    swapped_page->dirty = pte->dirty;
    swapped_page->last_accessed = pte->last_accessed;
    HASH_ADD(hh, swap->pages, page_id, sizeof(uint64_t), swapped_page);
    swap->num_swapped += 1;
    nswapout++;
    return 0;
}

void destroy_swap(swap_hash_t *swap) {
    if (swap == NULL) return;
    swapped_page_t *swapped_page, *tmp;
    HASH_ITER(hh, swap->pages, swapped_page, tmp) {
        HASH_DEL(swap->pages, swapped_page);
        free(swapped_page);
    }
    swap->num_swapped = 0;
}

int swap_in(swap_hash_t *swap, frame_desc_t *fd) {
    pte_t *pte = fd->pte;
    uint64_t page_key = (((uint64_t)fd->pid) << 32) | ((uint64_t)fd->vpn);
    swapped_page_t *swapped_page = NULL;
    HASH_FIND(hh, swap->pages, &page_key, sizeof(uint64_t), swapped_page);
    if (!swapped_page) {
        printf("vpn %d of process %d not found in swap\n", fd->vpn, fd->pid);
        return -1;
    }
    // A cópia em swap mantém-se: a página volta limpa e, se não for escrita,
    // não precisa de ser escrita outra vez na próxima evicção.
    pte->dirty = 0;
    pte->last_accessed = swapped_page->last_accessed;
    nswapin++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Pedido e evicção de páginas                                       */
/* ------------------------------------------------------------------ */

pte_t *page_request(pcb_t *pcb, frame_table_t *frame_table, swap_hash_t *swap, int vpn) {
    uint32_t current_time_ms = now_ms();
    npageacc++;

    pte_t *pte = find_page(&pcb->page_table, vpn);
    if (pte == NULL) {
        printf("ERROR: invalid vpn %d for process %d\n", vpn, pcb->pid);
        return NULL;
    }

    // Instante lógico deste acesso: o mesmo valor vai para a PTE e para o array
    uint32_t instante = ++relogio_logico;

    if (is_active(pte)) {                       // page hit
        printf("[VM] t=%u pid=%d vpn=%d HIT (já está na pfn=%d) last_accessed=%u\n",
               (unsigned)current_time_ms, (int)pcb->pid, vpn, (int)pte->pfn, (unsigned)instante);
        pte->last_accessed = instante;
        update_eviction_array(&frame_table->eviction_order, pte->pfn, instante);
        return pte;
    }

    npagefaults++;

    if (is_valid(pte)) {                        // está em swap
        int32_t next_pfn = pop_free_frame(&frame_table->free_stack);
        if (next_pfn == INVALID_PFN) {     // B2
            printf("ERROR: no free pframe to swap in vpn %d of process %d\n", vpn, pcb->pid);
            return NULL;
        }
        printf("[VM] t=%u pid=%d vpn=%d PAGE FAULT -> página está em swap: SWAP-IN (leitura do disco) para a pfn=%d last_accessed=%u\n",
               (unsigned)current_time_ms, (int)pcb->pid, vpn, (int)next_pfn, (unsigned)instante);
        frame_desc_t *fd = &frame_table->frames[next_pfn];
        fd->pte = pte;
        fd->pid = pcb->pid;
        fd->vpn = vpn;
        if (swap_in(swap, fd) < 0) {
            printf("WARNING: swap-in failed for vpn %d of process %d\n", vpn, pcb->pid);
        }
        pte->pfn = next_pfn;
        pte->last_accessed = instante;
        update_eviction_array(&frame_table->eviction_order, next_pfn, instante);
        return pte;
    }

    // Página nunca alocada → alocar frame livre
    int32_t next_pfn = pop_free_frame(&frame_table->free_stack);
    if (next_pfn == INVALID_PFN) {          // B2
        printf("ERROR: no free pframe to allocate vpn %d of process %d\n", vpn, pcb->pid);
        return NULL;
    }
    printf("[VM] t=%u pid=%d vpn=%d PAGE FAULT -> primeiro acesso: alocada a pfn=%d (sem leitura do disco) last_accessed=%u\n",
           (unsigned)current_time_ms, (int)pcb->pid, vpn, (int)next_pfn, (unsigned)instante);
    frame_desc_t *fd = &frame_table->frames[next_pfn];
    pte->pfn = next_pfn;
    fd->pte = pte;
    fd->pid = pcb->pid;
    fd->vpn = vpn;
    fd->pte->dirty = 1;                          // páginas novas nascem "dirty"
    pte->last_accessed = instante;
    update_eviction_array(&frame_table->eviction_order, next_pfn, instante);
    return pte;
}

int page_eviction(frame_table_t *frame_table, swap_hash_t *swap, int32_t min_pages_threshold) {
    if (frame_table->free_stack.top + 1 < min_pages_threshold) {
        printf("[VM] t=%u frames livres=%d < threshold=%d -> SUBSTITUIÇÃO de páginas (algoritmo %s)\n",
               (unsigned)now_ms(), frame_table->free_stack.top + 1, (int)min_pages_threshold,
               get_eviction_algo_str());
    }
    while (frame_table->free_stack.top + 1 < min_pages_threshold) {
        print_eviction_state(frame_table);   // estado ANTES da decisão
        int evict_pfn = evict(frame_table);
        if (evict_pfn == INVALID_PFN) {
            printf("No pframe to evict!\n");
            return -1;
        }
        frame_desc_t *fd = &frame_table->frames[evict_pfn];
        pte_t *pte = fd->pte;
        if (!pte) {
            printf("pfn %d has no valid vpn to evict!\n", evict_pfn);
            continue;
        }
        printf("[VM]   VÍTIMA escolhida pelo %s: pfn=%d (pid=%d vpn=%u) -> %s\n",
               get_eviction_algo_str(), evict_pfn, (int)fd->pid, (unsigned)fd->vpn,
               pte->dirty ? "suja (D=1): SWAP-OUT (escrita no disco)"
                          : "limpa (D=0): descartada, sem escrita no disco");
        pte->present = 0;
        if (pte->dirty) {
            if (swap_out(swap, fd) < 0) {
                printf("Failed to swap out vpn %d of process %d\n", fd->vpn, fd->pid);
            }
        }
        push_free_frame(&frame_table->free_stack, evict_pfn);
        // A frame fica livre: deixa de pertencer ao processo. Sem isto,
        // free_frames_from_memory() voltava a pô-la na pilha de livres quando o
        // processo terminasse (frame duplicada, perda de outras frames).
        fd->pte = NULL;
        fd->pid = -1;
        printf("[VM]   pfn=%d libertada; frames livres=%d\n",
               evict_pfn, frame_table->free_stack.top + 1);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Libertação de páginas quando o processo termina                   */
/* ------------------------------------------------------------------ */

int free_frames_from_memory(frame_table_t *frame_table, int32_t pid) {
    int count = 0;
    for (int i = 0; i < frame_table->num_pframes; i++) {
        frame_desc_t *fd = &frame_table->frames[i];
        if (fd->pid == pid) {
            push_free_frame(&frame_table->free_stack, i);
            remove_from_eviction_array(&frame_table->eviction_order, i);   // B3
            if (fd->pte) fd->pte->pfn = INVALID_PFN;
            fd->pte = NULL;
            fd->pid = -1;
            fd->vpn = 0;
            count++;
        }
    }
    return count;
}

int swap_del(swap_hash_t *swap, int32_t pid, int32_t vpn) {
    uint64_t page_key = (((uint64_t)pid) << 32) | ((uint64_t)vpn);
    swapped_page_t *swapped_page = NULL;
    HASH_FIND(hh, swap->pages, &page_key, sizeof(uint64_t), swapped_page);
    if (!swapped_page) return 0;
    HASH_DEL(swap->pages, swapped_page);
    free(swapped_page);
    swap->num_swapped -= 1;
    return 1;
}

int free_frames_from_swap(swap_hash_t *swap, int32_t pid, int32_t pages) {
    int count = 0;
    // As vpn válidas são 0..pages-1 (as mesmas que find_page() aceita)
    for (int i = 0; i < pages; i++) {
        count += swap_del(swap, pid, i);
    }
    return count;
}

void free_pages(frame_table_t *frame_table, swap_hash_t *swap, pcb_t *pcb) {
    int mem = free_frames_from_memory(frame_table, pcb->pid);
    int sw  = free_frames_from_swap(swap, pcb->pid, pcb->page_table.nvalid);
    for (uint32_t i = 0; i < pcb->page_table.nvalid; i++) {
        pcb->page_table.ptes[i].pfn = INVALID_PFN;
        pcb->page_table.ptes[i].present = 0;
    }
    printf("Process %d terminated: freed %d pframes from RAM, %d vpages from swap\n", pcb->pid, mem, sw);
    printf("%s stats: accesses=%d faults=%d swap-in=%d swap-out=%d fault-rate=%.3f\n",
           get_eviction_algo_str(), npageacc, npagefaults, nswapin, nswapout,
           npageacc ? (float)npagefaults / (float)npageacc : 0.0f);
}

/* ------------------------------------------------------------------ */
/* Estrutura de ordem de evicção                                     */
/* ------------------------------------------------------------------ */

int init_eviction_arr(array_t *array, int num_pframes) {
    if (array == NULL || num_pframes <= 0) return -1;
    array->ids = malloc((size_t)num_pframes * sizeof(array_elem_t));
    if (array->ids == NULL) {
        printf("Cannot allocate memory for eviction array\n");
        return -1;
    }
    array->top = -1;
    array->max_size = num_pframes;
    array->last_index = 0;
    srand((unsigned)time(NULL));   // usado pelo RANDOM
    return 0;
}

/**
 * FIFO: devolve a frame que está há mais tempo carregada (a da frente) e faz shift.
 */
int32_t fifo_eviction(array_t *fifo) {
    if (fifo == NULL || fifo->top < 0) return INVALID_PFN;
    int32_t pfn = fifo->ids[0].pfn;
    for (int i = 1; i <= fifo->top; ++i) {
        fifo->ids[i - 1] = fifo->ids[i];
    }
    fifo->top--;
    return pfn;
}

/**
 * Regista um acesso a `pfn` na estrutura de ordem de evicção.
 * Se a frame ainda não estiver registada, é acrescentada no fim (ordem FIFO).
 * No CLOCK é inserida imediatamente antes do ponteiro (o lugar da vítima no
 * relógio), para ser a última a ser examinada.
 * `timestamp` é o instante lógico do acesso (relogio_logico).
 */
int update_eviction_array(array_t *eviction_arr, int pfn, uint32_t timestamp) {
    if (eviction_arr == NULL || pfn < 0 || eviction_arr->top >= (eviction_arr->max_size - 1)) {
        // já registada? só atualizar timestamps / use bit
        if (eviction_arr) {
            for (int i = 0; i <= eviction_arr->top; i++) {
                if (eviction_arr->ids[i].pfn == (uint32_t)pfn) {
                    eviction_arr->ids[i].last_accessed = timestamp;
                    eviction_arr->ids[i].use_bit = 1;
                    return 1;
                }
            }
        }
        return 0;
    }
    for (int i = 0; i <= eviction_arr->top; i++) {
        if (eviction_arr->ids[i].pfn == (uint32_t)pfn) {
            eviction_arr->ids[i].last_accessed = timestamp;
            eviction_arr->ids[i].use_bit = 1;
            return 1;
        }
    }
    int pos = eviction_arr->top + 1;                    // por omissão: no fim
    if (eviction_algo == CLOCK && eviction_arr->last_index > 0) {
        // Com o ponteiro na posição 0, "antes do ponteiro" é o fim do array
        // (lista circular). Caso contrário, abre-se espaço na posição do
        // ponteiro e o ponteiro avança uma posição (continua na mesma frame).
        pos = eviction_arr->last_index;
        for (int i = eviction_arr->top; i >= pos; i--) {
            eviction_arr->ids[i + 1] = eviction_arr->ids[i];
        }
        eviction_arr->last_index++;
        printf("[VM]   CLOCK: pfn=%d inserida na posição %d, imediatamente antes do ponteiro "
               "(que passa para a posição %d)\n", pfn, pos, eviction_arr->last_index);
    }
    eviction_arr->top++;
    eviction_arr->ids[pos].pfn           = pfn;
    eviction_arr->ids[pos].last_accessed = timestamp;
    eviction_arr->ids[pos].use_bit       = 1;
    eviction_arr->ids[pos].periodos_sem_acesso = 0;
    return 1;
}

/**
 * B3: retira `pfn` da estrutura de ordem de evicção (quando a frame é
 * libertada porque o processo terminou).
 */
void remove_from_eviction_array(array_t *eviction_arr, int pfn) {
    if (eviction_arr == NULL) return;
    for (int i = 0; i <= eviction_arr->top; i++) {
        if (eviction_arr->ids[i].pfn == (uint32_t)pfn) {
            for (int j = i + 1; j <= eviction_arr->top; j++) {
                eviction_arr->ids[j - 1] = eviction_arr->ids[j];
            }
            eviction_arr->top--;
            // CLOCK: se saiu uma frame antes do ponteiro, o ponteiro recua uma
            // posição para continuar a apontar para a mesma frame.
            if (i < eviction_arr->last_index) {
                eviction_arr->last_index--;
            }
            if (eviction_arr->last_index > eviction_arr->top) {
                eviction_arr->last_index = 0;
            }
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Algoritmos de substituição (slides de Memória Virtual; OSTEP 22)   */
/* ------------------------------------------------------------------ */

/**
 * Retira do array o elemento da posição `pos` (shift para a esquerda, mantendo
 * a ordem dos restantes) e devolve a sua pfn.
 */
static int32_t remove_at(array_t *arr, int pos) {
    int32_t pfn = arr->ids[pos].pfn;
    for (int i = pos + 1; i <= arr->top; ++i) {
        arr->ids[i - 1] = arr->ids[i];
    }
    arr->top--;
    return pfn;
}

/**
 * Põe o bit R (PTE) e o use bit (array) da posição `pos` a 0. É o único sítio
 * onde estes bits são limpos, por isso ficam sempre iguais.
 */
static void limpa_bit_r(frame_table_t *ft, int pos) {
    array_t *arr = &ft->eviction_order;
    pte_t *pte = ft->frames[arr->ids[pos].pfn].pte;
    if (pte) pte->referenced = 0;
    arr->ids[pos].use_bit = 0;
}

/**
 * RANDOM (slides; OSTEP 22.4): escolhe ao acaso uma das frames ocupadas.
 * Simples e não determinístico; não usa informação sobre os acessos.
 */
int32_t random_eviction(array_t *arr) {
    if (arr == NULL || arr->top < 0) return INVALID_PFN;
    int candidatas = arr->top + 1;
    int pos = rand() % candidatas;
    printf("[VM]   RANDOM: sorteada a posição %d de %d candidatas (pfn=%u)\n",
           pos, candidatas, (unsigned)arr->ids[pos].pfn);
    return remove_at(arr, pos);
}

/**
 * LRU (slide 114; OSTEP 22.5): a cada acesso fica registado um timestamp
 * (last_accessed); expulsa-se a página com o timestamp mais antigo, ou seja,
 * a que não é usada há mais tempo. Não há empates: o relógio é lógico.
 */
int32_t lru_eviction(array_t *arr) {
    if (arr == NULL || arr->top < 0) return INVALID_PFN;
    int pos = 0;
    for (int i = 1; i <= arr->top; i++) {
        if (arr->ids[i].last_accessed < arr->ids[pos].last_accessed) {
            pos = i;
        }
    }
    printf("[VM]   LRU: menor last_accessed=%u na posição %d (pfn=%u): "
           "é a página não acedida há mais tempo -> vítima\n",
           (unsigned)arr->ids[pos].last_accessed, pos, (unsigned)arr->ids[pos].pfn);
    return remove_at(arr, pos);
}

/**
 * NRU — fim de período (slide 115: "o SO põe o use bit a 0 periodicamente").
 * Chamada depois de cada acesso; a cada NRU_PERIODO acessos, para cada frame:
 * se R=1 foi acedida neste período (contador a 0), senão o contador aumenta;
 * depois R=0 (e use=0).
 */
void nru_fim_periodo(frame_table_t *ft) {
    if (eviction_algo != NRU || relogio_logico % NRU_PERIODO != 0) return;
    array_t *arr = &ft->eviction_order;
    printf("[VM] fim do período NRU (acesso %u): reset dos bits R\n", (unsigned)relogio_logico);
    for (int i = 0; i <= arr->top; i++) {
        frame_desc_t *fd = &ft->frames[arr->ids[i].pfn];
        int r = fd->pte ? fd->pte->referenced : 0;
        if (r) arr->ids[i].periodos_sem_acesso = 0;
        else   arr->ids[i].periodos_sem_acesso++;
        limpa_bit_r(ft, i);
        printf("[VM]     pfn=%2u vpn=%2u R=%d -> períodos_sem_acesso=%u, R=0\n",
               (unsigned)arr->ids[i].pfn, (unsigned)fd->vpn, r,
               (unsigned)arr->ids[i].periodos_sem_acesso);
    }
}

/**
 * NRU (slides 115 e 117; OSTEP 22.6-22.7): usa o bit R para saber há quantos
 * períodos a página não é acedida.
 *   idade = R ? 0 : períodos_sem_acesso + 1   (R=1: acedida neste período)
 * Vítima: a de maior idade; em empate a limpa (D=0, não precisa de swap-out);
 * se continuar empatado, a mais antiga no array (a primeira encontrada).
 */
int32_t nru_eviction(frame_table_t *ft) {
    array_t *arr = &ft->eviction_order;
    if (arr->top < 0) return INVALID_PFN;
    int pos = -1;
    uint32_t idade_v = 0;
    int dirty_v = 0;
    for (int i = 0; i <= arr->top; i++) {
        pte_t *pte = ft->frames[arr->ids[i].pfn].pte;
        int r = pte ? pte->referenced : 0;
        int d = pte ? pte->dirty : 0;
        uint32_t idade = r ? 0 : arr->ids[i].periodos_sem_acesso + 1;
        // só troca se for estritamente melhor: em empate total fica a mais antiga
        if (pos < 0 || idade > idade_v || (idade == idade_v && d < dirty_v)) {
            pos = i;
            idade_v = idade;
            dirty_v = d;
        }
    }
    printf("[VM]   NRU: vítima na posição %d (pfn=%u): idade=%u (%s), D=%d; "
           "critério: maior idade, depois D=0, depois a mais antiga\n",
           pos, (unsigned)arr->ids[pos].pfn, (unsigned)idade_v,
           idade_v == 0 ? "R=1, acedida neste período" : "R=0",
           dirty_v);
    return remove_at(arr, pos);
}

/**
 * CLOCK (slide 115; OSTEP 22.8): as frames formam uma lista circular e o
 * ponteiro (last_index) começa onde a pesquisa anterior terminou.
 *   use=1 -> põe use=0 (e R=0) e avança;  use=0 -> essa é a vítima.
 * Ao retirar a vítima, o ponteiro fica a apontar para a frame seguinte.
 */
int32_t clock_eviction(frame_table_t *ft) {
    array_t *arr = &ft->eviction_order;
    if (arr->top < 0) return INVALID_PFN;
    if (arr->last_index > arr->top) arr->last_index = 0;
    printf("[VM]   CLOCK: ponteiro começa na posição %d\n", arr->last_index);
    while (arr->ids[arr->last_index].use_bit) {
        printf("[VM]   CLOCK: [%d] pfn=%u use=1 -> use=0, avança\n",
               arr->last_index, (unsigned)arr->ids[arr->last_index].pfn);
        limpa_bit_r(ft, arr->last_index);
        arr->last_index = (arr->last_index + 1) % (arr->top + 1);
    }
    int pos = arr->last_index;
    printf("[VM]   CLOCK: [%d] pfn=%u use=0 -> VÍTIMA\n", pos, (unsigned)arr->ids[pos].pfn);
    int32_t pfn = remove_at(arr, pos);
    // Depois do shift, a posição `pos` já tem a frame seguinte (wrap-around no fim)
    if (arr->last_index > arr->top) arr->last_index = 0;
    if (arr->top >= 0) {
        printf("[VM]   CLOCK: ponteiro fica na posição %d (pfn=%u)\n",
               arr->last_index, (unsigned)arr->ids[arr->last_index].pfn);
    }
    return pfn;
}

int evict(frame_table_t *frame_table) {
    array_t *eviction_arr = &frame_table->eviction_order;
    switch (eviction_algo) {
        case FIFO:
            return fifo_eviction(eviction_arr);
        case RANDOM:
            return random_eviction(eviction_arr);
        case LRU:
            return lru_eviction(eviction_arr);
        case NRU:
            return nru_eviction(frame_table);
        case CLOCK:
            return clock_eviction(frame_table);
        default:
            printf("Eviction algorithm '%s' not implemented yet\n", get_eviction_algo_str());
            return INVALID_PFN;
    }
}
