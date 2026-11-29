#include <kernel.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    CPUS = 4, SLOTS = 128, ROUNDS = 128,
    MIB = 1 << 20, HEAP_SIZE = 64 * MIB, MAX_REQUEST = 16 * MIB,
};

Area heap;
static _Thread_local int cpu;
int cpu_current(void) { return cpu; }
void putch(char ch) { putchar(ch); }

typedef struct {
    unsigned char *ptr;
    size_t size;
    unsigned char tag;
} Block;

// Audit trail: every live block is recorded exactly once. This catches a block
// being handed out twice, a free of an address kalloc never returned, and a
// caller/allocator disagreement about the block size.
enum { SHADOW_BUCKETS = 1 << 16, SHADOW_NODES = 1 << 17 };

typedef struct Span {
    struct Span *next;
    const void *ptr;
    size_t size;
} Span;

static Span *shadow_buckets[SHADOW_BUCKETS];
static Span shadow_spans[SHADOW_NODES];
static size_t shadow_spare[SHADOW_NODES];
static size_t shadow_spare_top;
static size_t shadow_live;
static pthread_mutex_t shadow_lock = PTHREAD_MUTEX_INITIALIZER;

static void shadow_reset(void) {
    memset(shadow_buckets, 0, sizeof(shadow_buckets));
    for (size_t i = 0; i < SHADOW_NODES; i++) {
        shadow_spare[i] = SHADOW_NODES - 1 - i;
    }
    shadow_spare_top = SHADOW_NODES;
    shadow_live = 0;
}

static size_t shadow_bucket(const void *ptr) {
    uintptr_t hash = (uintptr_t)ptr >> 3;
    hash ^= hash >> 17;
    hash *= 0x9e3779b1u;
    hash ^= hash >> 11;
    return (size_t)hash & (SHADOW_BUCKETS - 1);
}

static void shadow_track(const void *ptr, size_t size) {
    pthread_mutex_lock(&shadow_lock);
    size_t bucket = shadow_bucket(ptr);
    for (Span *span = shadow_buckets[bucket]; span; span = span->next) {
        assert(span->ptr != ptr);
    }
    assert(shadow_spare_top > 0);
    Span *span = &shadow_spans[shadow_spare[--shadow_spare_top]];
    span->ptr = ptr;
    span->size = size;
    span->next = shadow_buckets[bucket];
    shadow_buckets[bucket] = span;
    shadow_live++;
    pthread_mutex_unlock(&shadow_lock);
}

static void shadow_release(const void *ptr, size_t size) {
    pthread_mutex_lock(&shadow_lock);
    size_t bucket = shadow_bucket(ptr);
    Span **link = &shadow_buckets[bucket];
    while (*link && (*link)->ptr != ptr) link = &(*link)->next;
    assert(*link);
    Span *span = *link;
    assert(span->size == size);
    *link = span->next;
    shadow_spare[shadow_spare_top++] = (size_t)(span - shadow_spans);
    shadow_live--;
    pthread_mutex_unlock(&shadow_lock);
}

static void check_address(void *ptr, size_t size) {
    uintptr_t addr = (uintptr_t)ptr;
    size_t alignment = 2;
    while (alignment < size) alignment *= 2;
    assert(ptr && addr % alignment == 0);
    assert(addr >= (uintptr_t)heap.start && addr < (uintptr_t)heap.end);
    assert(size <= (uintptr_t)heap.end - addr);
}

static int by_address(const void *a, const void *b) {
    uintptr_t x = (uintptr_t)((const Block *)a)->ptr;
    uintptr_t y = (uintptr_t)((const Block *)b)->ptr;
    return (x > y) - (x < y);
}

static void check_disjoint(Block *blocks, size_t count) {
    qsort(blocks, count, sizeof(*blocks), by_address);
    for (size_t i = 1; i < count; i++) {
        assert(blocks[i - 1].ptr + blocks[i - 1].size <= blocks[i].ptr);
    }
}

static void check_boundaries(void) {
    for (size_t power = 2; power <= MAX_REQUEST; power *= 2) {
        for (size_t size = power - 1; size <= power + 1 && size <= MAX_REQUEST; size++) {
            void *ptr = pmm->alloc(size);
            check_address(ptr, size);
            shadow_track(ptr, size);
            memset(ptr, 0xaf, size);
            shadow_release(ptr, size);
            pmm->free(ptr);
        }
    }
    assert(shadow_live == 0);
    assert(pmm->alloc(MAX_REQUEST + 1) == NULL);
    assert(pmm->alloc(SIZE_MAX) == NULL);
}

// Measure how many equal-sized blocks fit, then release them on another CPU.
static size_t exhaust(size_t size) {
    size_t limit = HEAP_SIZE / size;
    Block *blocks = calloc(limit, sizeof(*blocks));
    assert(blocks);
    size_t count = 0;
    void *ptr;
    while ((ptr = pmm->alloc(size)) != NULL) {
        assert(count < limit);
        check_address(ptr, size);
        shadow_track(ptr, size);
        blocks[count++] = (Block){.ptr = ptr, .size = size};
    }
    // A single active CPU should be able to use the shared physical heap.
    assert(count >= limit / 2);
    check_disjoint(blocks, count);
    cpu = (cpu + 1) % CPUS;
    for (size_t i = 0; i < count; i++) {
        shadow_release(blocks[i].ptr, blocks[i].size);
        pmm->free(blocks[i].ptr);
    }
    free(blocks);
    assert(shadow_live == 0);
    return count;
}

static Block live[CPUS][SLOTS];
static pthread_barrier_t barrier;

static size_t random_size(unsigned *seed) {
    unsigned value = rand_r(seed);
    if (value % 16 == 0) return 4097 + value % 32768;
    if (value % 4 == 0) return 4096;
    return 1 + value % 128;
}

static void check_payload(Block block) {
    for (size_t i = 0; i < block.size; i++) assert(block.ptr[i] == block.tag);
}

static void *stress(void *arg) {
    cpu = *(int *)arg;
    unsigned seed = 1234 + cpu;
    for (int round = 0; round <= ROUNDS; round++) {
        // Rotate rows at each barrier so surviving blocks change ownership.
        Block *row = live[(cpu + round) % CPUS];
        for (int i = 0; i < SLOTS; i++) {
            if (row[i].ptr) {
                if (round != ROUNDS && rand_r(&seed) % 2) continue;
                check_payload(row[i]);
                shadow_release(row[i].ptr, row[i].size);
                pmm->free(row[i].ptr);
                row[i].ptr = NULL;
            }
            if (round != ROUNDS) {
                size_t size = random_size(&seed);
                unsigned char *ptr = pmm->alloc(size);
                check_address(ptr, size);
                shadow_track(ptr, size);
                unsigned char tag = rand_r(&seed);
                memset(ptr, tag, size);
                row[i] = (Block){ptr, size, tag};
            }
        }
        pthread_barrier_wait(&barrier);
        if (cpu == 0 && round != ROUNDS) {
            Block snapshot[CPUS * SLOTS];
            memcpy(snapshot, live, sizeof(snapshot));
            check_disjoint(snapshot, CPUS * SLOTS);
        }
        pthread_barrier_wait(&barrier);
    }
    return NULL;
}

int main(void) {
    // Exercise AM heaps whose ends fall between page and buddy boundaries.
    unsigned char *storage = malloc(HEAP_SIZE + 2);
    assert(storage);
    memset(storage, 0xcd, HEAP_SIZE + 2);
    heap = (Area){storage + 1, storage + 1 + HEAP_SIZE};
    shadow_reset();
    os->init();

    check_boundaries();
    size_t large_count = exhaust(MAX_REQUEST);
    size_t small_count = exhaust(1024);
    assert(exhaust(MAX_REQUEST) == large_count);
    assert(exhaust(1024) == small_count);

    pthread_t workers[CPUS];
    int ids[CPUS];
    assert(pthread_barrier_init(&barrier, NULL, CPUS) == 0);
    for (int i = 0; i < CPUS; i++) {
        ids[i] = i;
        assert(pthread_create(&workers[i], NULL, stress, &ids[i]) == 0);
    }
    for (int i = 0; i < CPUS; i++) assert(pthread_join(workers[i], NULL) == 0);
    assert(pthread_barrier_destroy(&barrier) == 0);
    assert(exhaust(MAX_REQUEST) == large_count);
    assert(storage[0] == 0xcd && storage[HEAP_SIZE + 1] == 0xcd);
    free(storage);
    printf("PASS: alignment, exhaustion/reuse (%zu x 1 KiB, %zu x 16 MiB), "
           "%d-CPU mixed allocations and remote frees\n", small_count, large_count, CPUS);
}
