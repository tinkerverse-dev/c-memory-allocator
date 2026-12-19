#ifndef TINKERVERSE_ALLOCATOR_H
#define TINKERVERSE_ALLOCATOR_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    ALLOC_FIRST_FIT = 0,
    ALLOC_BEST_FIT = 1,
    ALLOC_WORST_FIT = 2
} AllocPolicy;

typedef enum {
    ALLOC_OK = 0,
    ALLOC_ERR_OUT_OF_ARENA = 1,
    ALLOC_ERR_INVALID_MAGIC = 2,
    ALLOC_ERR_DOUBLE_FREE = 3,
    ALLOC_ERR_CANARY_CORRUPTED = 4,
    ALLOC_ERR_STRUCTURAL_CORRUPTION = 5
} AllocStatus;

typedef struct BlockHeader {
    uint64_t magic;
    size_t size;
    size_t requested_size;
    int is_free;
    int pad0;
    struct BlockHeader *prev;
    struct BlockHeader *next;
} BlockHeader;

typedef struct AllocStats {
    size_t arena_bytes;
    size_t total_blocks;
    size_t free_blocks;
    size_t used_blocks;
    size_t used_bytes;
    size_t free_bytes;
    size_t largest_free_block;
} AllocStats;

typedef struct ArenaAllocator {
    uint8_t *base;
    size_t arena_size;
    BlockHeader *head;
    AllocPolicy policy;
    pthread_mutex_t lock;
    int lock_initialized;
} ArenaAllocator;

int alloc_init(ArenaAllocator *arena, size_t min_bytes, AllocPolicy policy);
void alloc_destroy(ArenaAllocator *arena);
void alloc_set_policy(ArenaAllocator *arena, AllocPolicy policy);

void *my_malloc(ArenaAllocator *arena, size_t size);
void *my_calloc(ArenaAllocator *arena, size_t nmemb, size_t size);
void *my_realloc(ArenaAllocator *arena, void *ptr, size_t new_size);
void my_free(ArenaAllocator *arena, void *ptr);
AllocStatus my_free_checked(ArenaAllocator *arena, void *ptr);

AllocStatus alloc_validate_heap(ArenaAllocator *arena);
AllocStats alloc_get_stats(ArenaAllocator *arena);

#endif
