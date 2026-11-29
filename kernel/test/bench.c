// Throughput microbenchmark for the L1 pmm.
// Workload follows the manual: many small requests (<= 128 B), frequent whole
// pages, and no large blocks. Every thread owns one CPU shard.
#include <kernel.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    MAX_CPUS = 8, ITEMS = 31, MIB = 1 << 20, HEAP_MIB = 256,
};

Area heap;
static _Thread_local int cpu;
int cpu_current(void) { return cpu; }
void putch(char ch) { putchar(ch); }

static int threads = 1;
static long rounds = 500000;
static pthread_barrier_t start;

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void *worker(void *arg) {
    cpu = *(const int *)arg;
    unsigned char *small[ITEMS];
    pthread_barrier_wait(&start);
    for (long round = 0; round < rounds; round++) {
        for (int i = 0; i < ITEMS; i++) {
            small[i] = pmm->alloc(64);
            assert(small[i]);
            small[i][0] = (unsigned char)i;
        }
        unsigned char *page = pmm->alloc(4096);
        assert(page);
        page[0] = 0;
        for (int i = 0; i < ITEMS; i++) pmm->free(small[i]);
        pmm->free(page);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1) threads = atoi(argv[1]);
    if (argc > 2) rounds = atol(argv[2]);
    assert(threads >= 1 && threads <= MAX_CPUS && rounds > 0);

    unsigned char *storage = malloc(HEAP_MIB * MIB);
    assert(storage);
    heap = (Area){storage, storage + HEAP_MIB * MIB};
    os->init();

    pthread_t workers[MAX_CPUS];
    int ids[MAX_CPUS];
    assert(pthread_barrier_init(&start, NULL, (unsigned)threads + 1) == 0);
    for (int i = 0; i < threads; i++) {
        ids[i] = i;
        assert(pthread_create(&workers[i], NULL, worker, &ids[i]) == 0);
    }

    double begin = now();
    pthread_barrier_wait(&start);
    for (int i = 0; i < threads; i++) assert(pthread_join(workers[i], NULL) == 0);
    double elapsed = now() - begin;

    double pairs = (double)threads * (double)rounds * (ITEMS + 1);
    printf("%d thread%s: %.1f M pairs/s, %.1f ns/pair (%.3f s)\n", threads,
           threads > 1 ? "s" : "", pairs / elapsed / 1e6,
           elapsed / pairs * 1e9, elapsed);
    assert(pthread_barrier_destroy(&start) == 0);
    free(storage);
    return 0;
}
