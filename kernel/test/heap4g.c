// The OJ may hand pmm a heap of up to 4 GiB. Simulate one with an unaligned
// virtual mapping and check that pages drain and come back, and that naturally
// aligned 16 MiB blocks survive a full 4 KiB cycle.
#include <kernel.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

enum {
    PAGE = 4096, MIB = 1 << 20, HUGE = 16 * MIB, GIB = 1 << 30,
};

Area heap;
static int cpu;
int cpu_current(void) { return cpu; }
void putch(char ch) { putchar(ch); }

// Fill the heap with `size`-sized blocks, check each one, then release them all.
// A NULL return is final: kalloc already drained every shard cache and retried.
static size_t exhaust(size_t size) {
    size_t capacity = ((uintptr_t)heap.end - (uintptr_t)heap.start) / size + 1;
    void **blocks = malloc(capacity * sizeof(*blocks));
    assert(blocks);
    size_t count = 0;
    for (;;) {
        void *ptr = pmm->alloc(size);
        if (!ptr) break;
        uintptr_t addr = (uintptr_t)ptr;
        assert(count < capacity);
        assert(addr % size == 0);
        assert(addr >= (uintptr_t)heap.start);
        assert(addr + size <= (uintptr_t)heap.end);
        blocks[count++] = ptr;
    }
    for (size_t i = 0; i < count; i++) pmm->free(blocks[i]);
    free(blocks);
    return count;
}

int main(void) {
    assert(sizeof(uintptr_t) == 8);
    const size_t bytes = (size_t)4 * GIB;
    unsigned char *base = mmap(NULL, bytes + PAGE, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                               -1, 0);
    assert(base != MAP_FAILED);
    // Deliberately unaligned at both ends, like the AM heap.
    heap = (Area){base + 1, base + 1 + bytes};
    os->init();

    size_t huge0 = exhaust(HUGE);
    assert(huge0 > 0);
    size_t pages0 = exhaust(PAGE);
    size_t huge1 = exhaust(HUGE);
    size_t pages1 = exhaust(PAGE);
    assert(huge1 == huge0);
    assert(pages1 == pages0);
    printf("PASS: 4 GiB heap, %zu aligned 16 MiB blocks, %zu 4 KiB pages\n",
           huge0, pages0);
    assert(munmap(base, bytes + PAGE) == 0);
    return 0;
}
