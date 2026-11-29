#include <common.h>
#include <stdatomic.h>

enum { MAX_CPUS = 8, ITEMS = 144, ROUNDS = 80 };
static unsigned char *blocks[MAX_CPUS][ITEMS];
static atomic_int completed[MAX_CPUS];
static const size_t sizes[] = {1, 2, 17, 64, 99, 128, 257, 1023, 2049, 4096, 4097, 12345};

static void barrier(int cpu, int count, int phase) {
    atomic_store_explicit(&completed[cpu], phase, memory_order_release);
    for (int i = 0; i < count; i++) {
        while (atomic_load_explicit(&completed[i], memory_order_acquire) < phase) {}
    }
}

static size_t request(int cpu, int round, int slot) {
    return sizes[(cpu + round + slot) % (sizeof(sizes) / sizeof(sizes[0]))];
}

static void exercise(void) {
    int cpu = cpu_current(), count = cpu_count();
    assert(count > 0 && count <= MAX_CPUS);
    int peer = (cpu + 1) % count;

    for (int round = 0; round < ROUNDS; round++) {
        for (int i = 0; i < ITEMS; i++) {
            size_t size = request(cpu, round, i);
            size_t alignment = 2;
            while (alignment < size) alignment *= 2;
            unsigned char *ptr = pmm->alloc(size);
            uintptr_t addr = (uintptr_t)ptr;
            assert(ptr && addr % alignment == 0);
            assert(addr >= (uintptr_t)heap.start && addr <= (uintptr_t)heap.end - size);
            memset(ptr, (cpu * 47 + round + i) % 251, size);
            blocks[cpu][i] = ptr;
        }
        barrier(cpu, count, 2 * round + 1);

        for (int i = ITEMS - 1; i >= 0; i--) {
            unsigned char *ptr = blocks[peer][i];
            size_t size = request(peer, round, i);
            int tag = (peer * 47 + round + i) % 251;
            for (size_t j = 0; j < size; j++) assert(ptr[j] == tag);
            pmm->free(ptr);
        }
        barrier(cpu, count, 2 * round + 2);
    }

    if (cpu == 0) {
        void *large = pmm->alloc(1u << 24);
        assert(large && ((uintptr_t)large % (1u << 24)) == 0);
        pmm->free(large);
        printf("PASS: %d CPUs, %d allocation/free pairs\n", count, count * ITEMS * ROUNDS);
        halt(0);
    }
    for (;;) {}
}

int main(void) {
    os->init();
    mpe_init(exercise);
    return 1;
}
