#include "allocator.h"

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void test_arena_lifecycle_and_overflow_guards(void) {
    assert(alloc_init(NULL, 4096U, ALLOC_FIRST_FIT) == -1);
    assert(my_malloc(NULL, 32U) == NULL);
    assert(my_calloc(NULL, 2U, 16U) == NULL);
    assert(my_realloc(NULL, NULL, 32U) == NULL);
    assert(my_free_checked(NULL, NULL) == ALLOC_ERR_OUT_OF_ARENA);
    assert(alloc_validate_heap(NULL) == ALLOC_ERR_OUT_OF_ARENA);

    ArenaAllocator a;
    assert(alloc_init(&a, SIZE_MAX, ALLOC_FIRST_FIT) == -1);
    assert(alloc_init(&a, SIZE_MAX - 8U, ALLOC_FIRST_FIT) == -1);
    assert(alloc_init(&a, 128U, ALLOC_FIRST_FIT) == 0);
    assert(a.arena_size >= 4096U);
    assert(my_malloc(&a, SIZE_MAX) == NULL);
    assert(my_malloc(&a, SIZE_MAX - 4U) == NULL);
    assert(my_malloc(&a, a.arena_size) == NULL);
    assert(alloc_validate_heap(&a) == ALLOC_OK);

    alloc_destroy(&a);
    alloc_destroy(&a); /* idempotent */
}

static void test_alignment_splitting_and_coalescing(void) {
    ArenaAllocator a;
    assert(alloc_init(&a, 16384U, ALLOC_FIRST_FIT) == 0);

    size_t reqs[] = {0U, 1U, 7U, 15U, 16U, 17U, 33U, 65U};
    void *ptrs[8];
    for (size_t i = 0U; i < 8U; i++) {
        ptrs[i] = my_malloc(&a, reqs[i]);
        assert(ptrs[i] != NULL);
        assert(((uintptr_t)ptrs[i] & 15U) == 0U);
    }

    /* Free non-adjacent then bridge middle to trigger bidirectional 3-way coalesce */
    assert(my_free_checked(&a, ptrs[0]) == ALLOC_OK);
    assert(my_free_checked(&a, ptrs[2]) == ALLOC_OK);
    assert(my_free_checked(&a, ptrs[1]) == ALLOC_OK);
    assert(alloc_validate_heap(&a) == ALLOC_OK);

    for (size_t i = 3U; i < 8U; i++) {
        assert(my_free_checked(&a, ptrs[i]) == ALLOC_OK);
    }

    AllocStats st = alloc_get_stats(&a);
    assert(st.free_blocks == 1U && st.used_blocks == 0U && st.total_blocks == 1U);
    assert(alloc_validate_heap(&a) == ALLOC_OK);
    alloc_destroy(&a);
}

static void test_placement_policies_including_pinned_tail(void) {
    /* 1. Standard open-tail test: FIRST_FIT -> h1, BEST_FIT -> h2, WORST_FIT -> remainder tail */
    AllocPolicy policies[3] = {ALLOC_FIRST_FIT, ALLOC_BEST_FIT, ALLOC_WORST_FIT};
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
            assert(probe != h1 && probe != h2);
        }
        assert(alloc_validate_heap(&a) == ALLOC_OK);
        alloc_destroy(&a);
    }

    /* 2. Pinned-tail WORST_FIT chooses larger explicit hole (512B over 128B) */
    ArenaAllocator w;
    assert(alloc_init(&w, 16384U, ALLOC_FIRST_FIT) == 0);
    void *small_hole = my_malloc(&w, 128U);
    void *guard1 = my_malloc(&w, 32U);
    void *large_hole = my_malloc(&w, 512U);
    void *guard2 = my_malloc(&w, 32U);
    AllocStats st = alloc_get_stats(&w);
    void *tail_pin = my_malloc(&w, st.largest_free_block);
    assert(small_hole && guard1 && large_hole && guard2 && tail_pin);

    my_free(&w, small_hole);
    my_free(&w, large_hole);
    alloc_set_policy(&w, ALLOC_WORST_FIT);
    void *picked = my_malloc(&w, 64U);
    assert(picked == large_hole);
    assert(alloc_validate_heap(&w) == ALLOC_OK);
    alloc_destroy(&w);
}

static void test_calloc_and_realloc_edge_cases(void) {
    ArenaAllocator a;
    assert(alloc_init(&a, 16384U, ALLOC_FIRST_FIT) == 0);

    /* calloc overflow & zero-initialization */
    assert(my_calloc(&a, (SIZE_MAX / 2U) + 1U, 4U) == NULL);

    uint8_t *dirty = (uint8_t *)my_malloc(&a, 64U);
    assert(dirty != NULL);
    memset(dirty, 0xCC, 64U);
    my_free(&a, dirty);

    uint8_t *z = (uint8_t *)my_calloc(&a, 4U, 16U);
    assert(z != NULL);
    for (size_t i = 0U; i < 64U; i++) {
        assert(z[i] == 0U);
    }
    my_free(&a, z);

    uint8_t *z0 = (uint8_t *)my_calloc(&a, 0U, 100U);
    assert(z0 != NULL);
    for (size_t i = 0U; i < 16U; i++) {
        assert(z0[i] == 0U);
    }
    my_free(&a, z0);

    /* realloc(NULL, n) acts like malloc; realloc(p, 0) frees */
    uint8_t *r0 = (uint8_t *)my_realloc(&a, NULL, 48U);
    assert(r0 != NULL);
    assert(my_realloc(&a, r0, 0U) == NULL);
    assert(alloc_get_stats(&a).used_blocks == 0U);

    /* In-place forward growth + shrink with neighbor coalesce + relocation + OOM preservation */
    uint8_t *p = (uint8_t *)my_malloc(&a, 32U);
    void *adj = my_malloc(&a, 256U);
    void *pin = my_malloc(&a, 32U);
    assert(p != NULL && adj != NULL && pin != NULL);
    memset(p, 0x5A, 32U);

    my_free(&a, adj);
    uint8_t *grown = (uint8_t *)my_realloc(&a, p, 224U);
    assert(grown == p);
    for (int i = 0; i < 32; i++) {
        assert(grown[i] == 0x5AU);
    }

    /* Shrink while adjacent right block is free -> must coalesce split tail with free neighbor */
    uint8_t *shrunk = (uint8_t *)my_realloc(&a, grown, 32U);
    assert(shrunk == p);
    assert(alloc_validate_heap(&a) == ALLOC_OK);

    /* Relocation when adjacent space is insufficient */
    uint8_t *reloc = (uint8_t *)my_realloc(&a, shrunk, 512U);
    assert(reloc != NULL && reloc != shrunk);
    for (int i = 0; i < 32; i++) {
        assert(reloc[i] == 0x5AU);
    }

    /* OOM realloc returns NULL and keeps existing allocation intact */
    assert(my_realloc(&a, reloc, a.arena_size * 2U) == NULL);
    for (int i = 0; i < 32; i++) {
        assert(reloc[i] == 0x5AU);
    }
    assert(alloc_validate_heap(&a) == ALLOC_OK);
    alloc_destroy(&a);
}

static void test_safety_guards_and_corruption_detection(void) {
    ArenaAllocator a;
    assert(alloc_init(&a, 8192U, ALLOC_FIRST_FIT) == 0);

    assert(my_free_checked(&a, NULL) == ALLOC_OK);

    /* Foreign stack pointer rejected */
    int stack_var = 123;
    assert(my_free_checked(&a, &stack_var) == ALLOC_ERR_OUT_OF_ARENA);

    /* Unaligned interior pointer rejected safely (no UBSan misaligned dereference) */
    uint8_t *buf = (uint8_t *)my_malloc(&a, 128U);
    assert(buf != NULL);
    assert(my_free_checked(&a, buf + 1U) == ALLOC_ERR_INVALID_MAGIC);
    assert(my_free_checked(&a, buf + 8U) == ALLOC_ERR_INVALID_MAGIC);

    /* 16B-aligned forged interior pointer containing BLOCK_MAGIC rejected by list walk */
    uint64_t fake_magic = 0xA110CA7E5AFE0001ULL;
    memcpy(buf + 16U, &fake_magic, sizeof(fake_magic));
    assert(my_free_checked(&a, buf + 16U + sizeof(BlockHeader)) == ALLOC_ERR_INVALID_MAGIC);

    /* Double-free detection */
    assert(my_free_checked(&a, buf) == ALLOC_OK);
    assert(my_free_checked(&a, buf) == ALLOC_ERR_DOUBLE_FREE);

    /* 1-byte overflow past payload corrupts footer canary */
    uint8_t *over = (uint8_t *)my_malloc(&a, 16U);
    assert(over != NULL);
    over[16] = 0xFFU;
    assert(alloc_validate_heap(&a) == ALLOC_ERR_CANARY_CORRUPTED);
    assert(my_free_checked(&a, over) == ALLOC_ERR_CANARY_CORRUPTED);

    /* Structural corruption: SIZE_MAX-wrapping block size & broken back-link (no UBSan wrap) */
    size_t orig_size = a.head->size;
    a.head->size = SIZE_MAX - 10U;
    assert(alloc_validate_heap(&a) == ALLOC_ERR_STRUCTURAL_CORRUPTION);
    assert(my_free_checked(&a, over) == ALLOC_ERR_STRUCTURAL_CORRUPTION);
    a.head->size = orig_size;

    BlockHeader *orig_prev = a.head->prev;
    a.head->prev = a.head;
    assert(alloc_validate_heap(&a) == ALLOC_ERR_STRUCTURAL_CORRUPTION);
    a.head->prev = orig_prev;

    alloc_destroy(&a);
}

static void test_fragmentation_stress_and_exhaustion(void) {
    ArenaAllocator a;
    assert(alloc_init(&a, 32768U, ALLOC_BEST_FIT) == 0);

    void *slots[128] = {NULL};
    size_t allocated = 0U;
    for (size_t i = 0U; i < 128U; i++) {
        slots[i] = my_malloc(&a, 128U);
        if (slots[i] != NULL) {
            memset(slots[i], (int)(i & 0xFFU), 128U);
            allocated++;
        }
    }
    assert(allocated > 50U);

    /* Free even slots to create checkerboard fragmentation */
    for (size_t i = 0U; i < 128U; i += 2U) {
        if (slots[i] != NULL) {
            assert(my_free_checked(&a, slots[i]) == ALLOC_OK);
            slots[i] = NULL;
        }
    }
    assert(alloc_validate_heap(&a) == ALLOC_OK);

    /* Refill half-sized blocks into fragmented holes */
    for (size_t i = 0U; i < 128U; i += 2U) {
        slots[i] = my_malloc(&a, 48U);
        if (slots[i] != NULL) {
            memset(slots[i], 0xEE, 48U);
        }
    }
    assert(alloc_validate_heap(&a) == ALLOC_OK);

    /* Free everything and verify complete coalescing to 1 free block */
    for (size_t i = 0U; i < 128U; i++) {
        if (slots[i] != NULL) {
            assert(my_free_checked(&a, slots[i]) == ALLOC_OK);
        }
    }
    AllocStats st = alloc_get_stats(&a);
    assert(st.used_blocks == 0U && st.free_blocks == 1U && st.total_blocks == 1U);
    assert(alloc_validate_heap(&a) == ALLOC_OK);
    alloc_destroy(&a);
}

typedef struct {
    ArenaAllocator *arena;
    uint8_t tag;
} WorkerArg;

static void *worker_stress(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    for (int iter = 0; iter < 200; iter++) {
        size_t sz = (size_t)(((iter * 37) % 192) + 16);
        uint8_t *p = (uint8_t *)my_malloc(wa->arena, sz);
        if (p != NULL) {
            memset(p, wa->tag, sz);
            if ((iter % 4) == 0) {
                size_t nsz = sz + 32U;
                uint8_t *q = (uint8_t *)my_realloc(wa->arena, p, nsz);
                if (q != NULL) {
                    p = q;
                    for (size_t k = 0U; k < sz; k++) {
                        assert(p[k] == wa->tag);
                    }
                    memset(p + sz, wa->tag, nsz - sz);
                    sz = nsz;
                }
            }
            for (size_t k = 0U; k < sz; k++) {
                assert(p[k] == wa->tag);
            }
            assert(my_free_checked(wa->arena, p) == ALLOC_OK);
        }
    }
    return NULL;
}

static void test_multithreaded_arena_concurrency(void) {
    ArenaAllocator a;
    assert(alloc_init(&a, 262144U, ALLOC_FIRST_FIT) == 0);

    pthread_t threads[4];
    WorkerArg args[4];
    for (int i = 0; i < 4; i++) {
        args[i].arena = &a;
        args[i].tag = (uint8_t)(0xA0 + i);
        assert(pthread_create(&threads[i], NULL, worker_stress, &args[i]) == 0);
    }
    for (int i = 0; i < 4; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
    }

    AllocStats st = alloc_get_stats(&a);
    assert(st.used_blocks == 0U && st.free_blocks == 1U);
    assert(alloc_validate_heap(&a) == ALLOC_OK);
    alloc_destroy(&a);
}

int main(void) {
    test_arena_lifecycle_and_overflow_guards();
    test_alignment_splitting_and_coalescing();
    test_placement_policies_including_pinned_tail();
    test_calloc_and_realloc_edge_cases();
    test_safety_guards_and_corruption_detection();
    test_fragmentation_stress_and_exhaustion();
    test_multithreaded_arena_concurrency();
    printf("c-memory-allocator: 7/7 tests passed\n");
    return 0;
}
