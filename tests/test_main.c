#include "allocator.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void test_alignment_splitting_and_coalescing(void) {
    ArenaAllocator a;
    assert(alloc_init(&a, 16384U, ALLOC_FIRST_FIT) == 0);

    void *p1 = my_malloc(&a, 17U);
    void *p2 = my_malloc(&a, 33U);
    void *p3 = my_malloc(&a, 65U);
    assert(p1 != NULL && p2 != NULL && p3 != NULL);
    assert(((uintptr_t)p1 & 15U) == 0U);
    assert(((uintptr_t)p2 & 15U) == 0U);
    assert(((uintptr_t)p3 & 15U) == 0U);

    assert(my_free_checked(&a, p1) == ALLOC_OK);
    assert(my_free_checked(&a, p3) == ALLOC_OK);
    assert(my_free_checked(&a, p2) == ALLOC_OK);

    AllocStats st = alloc_get_stats(&a);
    assert(st.free_blocks == 1U);
    assert(st.used_blocks == 0U);
    assert(alloc_validate_heap(&a) == ALLOC_OK);
    alloc_destroy(&a);
}

static void test_placement_policies(void) {
    AllocPolicy policies[3] = {ALLOC_FIRST_FIT, ALLOC_BEST_FIT, ALLOC_WORST_FIT};
    void *targets[3] = {NULL, NULL, NULL};

    for (int i = 0; i < 3; i++) {
        ArenaAllocator a;
        assert(alloc_init(&a, 32768U, policies[i]) == 0);

        void *h1 = my_malloc(&a, 256U);
        void *pin1 = my_malloc(&a, 32U);
        void *h2 = my_malloc(&a, 64U);
        void *pin2 = my_malloc(&a, 32U);
        assert(h1 != NULL && pin1 != NULL && h2 != NULL && pin2 != NULL);

        my_free(&a, h1);
        my_free(&a, h2);

        void *probe = my_malloc(&a, 48U);
        assert(probe != NULL);
        if (policies[i] == ALLOC_FIRST_FIT) {
            assert(probe == h1);
        } else if (policies[i] == ALLOC_BEST_FIT) {
            assert(probe == h2);
        } else {
            /* Worst fit chooses the largest remainder tail block after pin2 */
            assert(probe != h1 && probe != h2);
        }
        targets[i] = probe;
        (void)targets;
        alloc_destroy(&a);
    }
}

static void test_realloc_in_place_and_relocation(void) {
    ArenaAllocator a;
    assert(alloc_init(&a, 16384U, ALLOC_FIRST_FIT) == 0);

    uint8_t *p = (uint8_t *)my_malloc(&a, 32U);
    void *adj = my_malloc(&a, 128U);
    void *pin = my_malloc(&a, 32U);
    assert(p != NULL && adj != NULL && pin != NULL);
    memset(p, 0x5A, 32U);

    my_free(&a, adj);
    uint8_t *grown = (uint8_t *)my_realloc(&a, p, 96U);
    assert(grown == p);
    for (int i = 0; i < 32; i++) {
        assert(grown[i] == 0x5AU);
    }

    uint8_t *reloc = (uint8_t *)my_realloc(&a, grown, 512U);
    assert(reloc != NULL && reloc != grown);
    assert(reloc[0] == 0x5AU);

    assert(alloc_validate_heap(&a) == ALLOC_OK);
    alloc_destroy(&a);
}

static void test_double_free_and_canary_corruption(void) {
    ArenaAllocator a;
    assert(alloc_init(&a, 8192U, ALLOC_FIRST_FIT) == 0);

    uint8_t *buf = (uint8_t *)my_malloc(&a, 16U);
    assert(buf != NULL);
    assert(my_free_checked(&a, buf) == ALLOC_OK);
    assert(my_free_checked(&a, buf) == ALLOC_ERR_DOUBLE_FREE);

    uint8_t *over = (uint8_t *)my_malloc(&a, 16U);
    assert(over != NULL);
    over[16] = 0xFF;
    assert(alloc_validate_heap(&a) == ALLOC_ERR_CANARY_CORRUPTED);
    assert(my_free_checked(&a, over) == ALLOC_ERR_CANARY_CORRUPTED);

    alloc_destroy(&a);
}

int main(void) {
    test_alignment_splitting_and_coalescing();
    test_placement_policies();
    test_realloc_in_place_and_relocation();
    test_double_free_and_canary_corruption();
    printf("c-memory-allocator: 4/4 tests passed\n");
    return 0;
}
