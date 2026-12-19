#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _DEFAULT_SOURCE
#endif

#include "allocator.h"

#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#define BLOCK_MAGIC 0xA110CA7E5AFE0001ULL
#define FOOTER_CANARY 0xDEADC0DECAFEBABEULL
#define FOOTER_SIZE 16U
#define MIN_SPLIT_PAYLOAD 16U

_Static_assert(sizeof(BlockHeader) % 16U == 0U, "BlockHeader must remain 16-byte aligned");

static int align16_checked(size_t n, size_t *out) {
    if (n == 0U) {
        *out = 16U;
        return 0;
    }
    if (n > SIZE_MAX - 15U) {
        return -1;
    }
    *out = (n + 15U) & ~((size_t)15U);
    return 0;
}

static int round_up_page_checked(size_t n, size_t *out) {
    long ps = sysconf(_SC_PAGESIZE);
    size_t page = (ps > 0) ? (size_t)ps : 4096U;
    size_t rem = n % page;
    if (rem == 0U) {
        *out = n;
        return 0;
    }
    size_t add = page - rem;
    if (n > SIZE_MAX - add) {
        return -1;
    }
    *out = n + add;
    return 0;
}

static uint8_t *payload_ptr(BlockHeader *blk) {
    return ((uint8_t *)blk) + sizeof(BlockHeader);
}

static void write_footer_canary(BlockHeader *blk) {
    uint64_t canary = FOOTER_CANARY;
    uint8_t *footer = payload_ptr(blk) + blk->size;
    memcpy(footer, &canary, sizeof(canary));
}

static int verify_footer_canary(const BlockHeader *blk) {
    uint64_t canary = 0ULL;
    const uint8_t *footer = ((const uint8_t *)blk) + sizeof(BlockHeader) + blk->size;
    memcpy(&canary, footer, sizeof(canary));
    return canary == FOOTER_CANARY;
}

static BlockHeader *coalesce_unlocked(BlockHeader *blk) {
    if (blk->next != NULL && blk->next->is_free) {
        BlockHeader *rhs = blk->next;
        blk->size += sizeof(BlockHeader) + FOOTER_SIZE + rhs->size;
        blk->next = rhs->next;
        if (rhs->next != NULL) {
            rhs->next->prev = blk;
        }
    }
    if (blk->prev != NULL && blk->prev->is_free) {
        BlockHeader *lhs = blk->prev;
        lhs->size += sizeof(BlockHeader) + FOOTER_SIZE + blk->size;
        lhs->next = blk->next;
        if (blk->next != NULL) {
            blk->next->prev = lhs;
        }
        blk = lhs;
    }
    blk->requested_size = 0U;
    write_footer_canary(blk);
    return blk;
}

static void split_block_unlocked(BlockHeader *blk, size_t needed_aligned, size_t raw_req) {
    size_t overhead = sizeof(BlockHeader) + FOOTER_SIZE;
    if (blk->size >= needed_aligned + overhead + MIN_SPLIT_PAYLOAD) {
        uint8_t *next_addr = payload_ptr(blk) + needed_aligned + FOOTER_SIZE;
        BlockHeader *tail = (BlockHeader *)next_addr;
        tail->magic = BLOCK_MAGIC;
        tail->size = blk->size - needed_aligned - overhead;
        tail->requested_size = 0U;
        tail->is_free = 1;
        tail->pad0 = 0;
        tail->prev = blk;
        tail->next = blk->next;
        if (blk->next != NULL) {
            blk->next->prev = tail;
        }
        blk->next = tail;
        blk->size = needed_aligned;
        if (tail->next != NULL && tail->next->is_free) {
            (void)coalesce_unlocked(tail);
        } else {
            write_footer_canary(tail);
        }
    }
    blk->requested_size = raw_req;
    blk->is_free = 0;
    write_footer_canary(blk);
}

static BlockHeader *find_candidate_unlocked(ArenaAllocator *arena, size_t needed) {
    BlockHeader *cur = arena->head;
    BlockHeader *best = NULL;

    while (cur != NULL) {
        if (cur->magic != BLOCK_MAGIC) {
            return NULL;
        }
        if (cur->is_free && cur->size >= needed) {
            if (arena->policy == ALLOC_FIRST_FIT) {
                return cur;
            }
            if (arena->policy == ALLOC_BEST_FIT) {
                if (best == NULL || cur->size < best->size) {
                    best = cur;
                }
            } else {
                if (best == NULL || cur->size > best->size) {
                    best = cur;
                }
            }
        }
        cur = cur->next;
    }
    return best;
}

static BlockHeader *block_from_payload_unlocked(const ArenaAllocator *arena, void *ptr, AllocStatus *status_out) {
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t start = (uintptr_t)arena->base;
    uintptr_t end = start + arena->arena_size;
    if (p < start + sizeof(BlockHeader) || p >= end) {
        *status_out = ALLOC_ERR_OUT_OF_ARENA;
        return NULL;
    }
    if (((p - start) & 15U) != 0U) {
        *status_out = ALLOC_ERR_INVALID_MAGIC;
        return NULL;
    }

    size_t max_blocks = arena->arena_size / sizeof(BlockHeader);
    size_t visited = 0U;
    BlockHeader *cur = arena->head;
    while (cur != NULL && visited <= max_blocks) {
        uintptr_t cur_addr = (uintptr_t)cur;
        if (cur_addr < start || cur_addr > end - sizeof(BlockHeader) || ((cur_addr - start) & 15U) != 0U) {
            *status_out = ALLOC_ERR_STRUCTURAL_CORRUPTION;
            return NULL;
        }
        if (cur->magic != BLOCK_MAGIC) {
            *status_out = ALLOC_ERR_INVALID_MAGIC;
            return NULL;
        }
        size_t rem = (size_t)(end - cur_addr);
        if ((cur->size & 15U) != 0U || rem < sizeof(BlockHeader) + FOOTER_SIZE
            || cur->size > rem - sizeof(BlockHeader) - FOOTER_SIZE) {
            *status_out = ALLOC_ERR_STRUCTURAL_CORRUPTION;
            return NULL;
        }
        if (payload_ptr(cur) == (uint8_t *)ptr) {
            if (!verify_footer_canary(cur)) {
                *status_out = ALLOC_ERR_CANARY_CORRUPTED;
                return NULL;
            }
            if (cur->is_free) {
                *status_out = ALLOC_ERR_DOUBLE_FREE;
                return NULL;
            }
            *status_out = ALLOC_OK;
            return cur;
        }
        cur = cur->next;
        visited++;
    }
    *status_out = ALLOC_ERR_INVALID_MAGIC;
    return NULL;
}

static void *malloc_unlocked(ArenaAllocator *arena, size_t size) {
    if (arena == NULL || arena->base == NULL) {
        return NULL;
    }
    size_t needed = 0U;
    if (align16_checked(size, &needed) != 0 || needed >= arena->arena_size) {
        return NULL;
    }
    BlockHeader *cand = find_candidate_unlocked(arena, needed);
    if (cand == NULL) {
        return NULL;
    }
    split_block_unlocked(cand, needed, size);
    return payload_ptr(cand);
}

static AllocStatus free_checked_unlocked(ArenaAllocator *arena, void *ptr) {
    if (arena == NULL || arena->base == NULL) {
        return ALLOC_ERR_OUT_OF_ARENA;
    }
    if (ptr == NULL) {
        return ALLOC_OK;
    }
    AllocStatus st = ALLOC_OK;
    BlockHeader *blk = block_from_payload_unlocked(arena, ptr, &st);
    if (blk == NULL) {
        return st;
    }
    blk->is_free = 1;
    (void)coalesce_unlocked(blk);
    return ALLOC_OK;
}

int alloc_init(ArenaAllocator *arena, size_t min_bytes, AllocPolicy policy) {
    if (arena == NULL) {
        return -1;
    }
    memset(arena, 0, sizeof(*arena));

    size_t min_req = (min_bytes < 4096U) ? 4096U : min_bytes;
    size_t min_payload = 0U;
    if (align16_checked(min_req, &min_payload) != 0) {
        return -1;
    }
    size_t overhead = sizeof(BlockHeader) + FOOTER_SIZE;
    if (min_payload > SIZE_MAX - overhead) {
        return -1;
    }
    size_t total = 0U;
    if (round_up_page_checked(min_payload + overhead, &total) != 0) {
        return -1;
    }
    void *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return -1;
    }

    if (pthread_mutex_init(&arena->lock, NULL) != 0) {
        munmap(mem, total);
        return -1;
    }

    arena->base = (uint8_t *)mem;
    arena->arena_size = total;
    arena->policy = policy;
    arena->lock_initialized = 1;
    arena->head = (BlockHeader *)mem;
    arena->head->magic = BLOCK_MAGIC;
    arena->head->size = total - overhead;
    arena->head->requested_size = 0U;
    arena->head->is_free = 1;
    arena->head->pad0 = 0;
    arena->head->prev = NULL;
    arena->head->next = NULL;
    write_footer_canary(arena->head);
    return 0;
}

void alloc_destroy(ArenaAllocator *arena) {
    if (arena == NULL) {
        return;
    }
    if (arena->base != NULL) {
        munmap(arena->base, arena->arena_size);
        arena->base = NULL;
        arena->arena_size = 0U;
        arena->head = NULL;
    }
    if (arena->lock_initialized) {
        (void)pthread_mutex_destroy(&arena->lock);
        arena->lock_initialized = 0;
    }
}

void alloc_set_policy(ArenaAllocator *arena, AllocPolicy policy) {
    if (arena == NULL || !arena->lock_initialized) {
        return;
    }
    pthread_mutex_lock(&arena->lock);
    arena->policy = policy;
    pthread_mutex_unlock(&arena->lock);
}

void *my_malloc(ArenaAllocator *arena, size_t size) {
    if (arena == NULL || arena->base == NULL || !arena->lock_initialized) {
        return NULL;
    }
    pthread_mutex_lock(&arena->lock);
    void *p = malloc_unlocked(arena, size);
    pthread_mutex_unlock(&arena->lock);
    return p;
}

void *my_calloc(ArenaAllocator *arena, size_t nmemb, size_t size) {
    if (arena == NULL || arena->base == NULL || !arena->lock_initialized) {
        return NULL;
    }
    if (nmemb == 0U || size == 0U) {
        void *p = my_malloc(arena, 16U);
        if (p != NULL) {
            memset(p, 0, 16U);
        }
        return p;
    }
    if (nmemb > SIZE_MAX / size) {
        return NULL;
    }
    size_t total = nmemb * size;
    void *p = my_malloc(arena, total);
    if (p != NULL) {
        memset(p, 0, total);
    }
    return p;
}

AllocStatus my_free_checked(ArenaAllocator *arena, void *ptr) {
    if (arena == NULL || arena->base == NULL || !arena->lock_initialized) {
        return ALLOC_ERR_OUT_OF_ARENA;
    }
    pthread_mutex_lock(&arena->lock);
    AllocStatus st = free_checked_unlocked(arena, ptr);
    pthread_mutex_unlock(&arena->lock);
    return st;
}

void my_free(ArenaAllocator *arena, void *ptr) {
    (void)my_free_checked(arena, ptr);
}

void *my_realloc(ArenaAllocator *arena, void *ptr, size_t new_size) {
    if (arena == NULL || arena->base == NULL || !arena->lock_initialized) {
        return NULL;
    }
    if (ptr == NULL) {
        return my_malloc(arena, new_size);
    }
    if (new_size == 0U) {
        my_free(arena, ptr);
        return NULL;
    }
    size_t needed = 0U;
    if (align16_checked(new_size, &needed) != 0 || needed >= arena->arena_size) {
        return NULL;
    }

    pthread_mutex_lock(&arena->lock);
    AllocStatus st = ALLOC_OK;
    BlockHeader *blk = block_from_payload_unlocked(arena, ptr, &st);
    if (blk == NULL) {
        pthread_mutex_unlock(&arena->lock);
        return NULL;
    }
    if (blk->size >= needed) {
        split_block_unlocked(blk, needed, new_size);
        pthread_mutex_unlock(&arena->lock);
        return ptr;
    }
    if (blk->next != NULL && blk->next->is_free) {
        size_t combined = blk->size + sizeof(BlockHeader) + FOOTER_SIZE + blk->next->size;
        if (combined >= needed) {
            BlockHeader *rhs = blk->next;
            blk->size = combined;
            blk->next = rhs->next;
            if (rhs->next != NULL) {
                rhs->next->prev = blk;
            }
            split_block_unlocked(blk, needed, new_size);
            pthread_mutex_unlock(&arena->lock);
            return ptr;
        }
    }
    size_t copy_bytes = blk->requested_size < new_size ? blk->requested_size : new_size;
    void *next_ptr = malloc_unlocked(arena, new_size);
    if (next_ptr == NULL) {
        pthread_mutex_unlock(&arena->lock);
        return NULL;
    }
    if (copy_bytes > 0U) {
        memcpy(next_ptr, ptr, copy_bytes);
    }
    (void)free_checked_unlocked(arena, ptr);
    pthread_mutex_unlock(&arena->lock);
    return next_ptr;
}

AllocStatus alloc_validate_heap(ArenaAllocator *arena) {
    if (arena == NULL || arena->base == NULL || !arena->lock_initialized) {
        return ALLOC_ERR_OUT_OF_ARENA;
    }
    pthread_mutex_lock(&arena->lock);
    const BlockHeader *cur = arena->head;
    const BlockHeader *prev = NULL;
    size_t accounted = 0U;
    size_t max_blocks = arena->arena_size / sizeof(BlockHeader);
    size_t count = 0U;
    AllocStatus res = ALLOC_OK;

    uintptr_t start = (uintptr_t)arena->base;
    uintptr_t end = start + arena->arena_size;
    while (cur != NULL) {
        if (++count > max_blocks) {
            res = ALLOC_ERR_STRUCTURAL_CORRUPTION;
            break;
        }
        uintptr_t cur_addr = (uintptr_t)cur;
        if (cur_addr < start || cur_addr > end - sizeof(BlockHeader) || ((cur_addr - start) & 15U) != 0U) {
            res = ALLOC_ERR_STRUCTURAL_CORRUPTION;
            break;
        }
        if (cur->magic != BLOCK_MAGIC) {
            res = ALLOC_ERR_INVALID_MAGIC;
            break;
        }
        if (cur->prev != prev) {
            res = ALLOC_ERR_STRUCTURAL_CORRUPTION;
            break;
        }
        size_t rem = arena->arena_size - accounted;
        if ((cur->size & 15U) != 0U || rem < sizeof(BlockHeader) + FOOTER_SIZE
            || cur->size > rem - sizeof(BlockHeader) - FOOTER_SIZE) {
            res = ALLOC_ERR_STRUCTURAL_CORRUPTION;
            break;
        }
        size_t span = sizeof(BlockHeader) + cur->size + FOOTER_SIZE;
        if (!verify_footer_canary(cur)) {
            res = ALLOC_ERR_CANARY_CORRUPTED;
            break;
        }
        if (cur->next != NULL) {
            const uint8_t *expected_next = ((const uint8_t *)cur) + span;
            if ((const uint8_t *)cur->next != expected_next) {
                res = ALLOC_ERR_STRUCTURAL_CORRUPTION;
                break;
            }
            if (cur->is_free && cur->next->is_free) {
                res = ALLOC_ERR_STRUCTURAL_CORRUPTION;
                break;
            }
        }
        accounted += span;
        prev = cur;
        cur = cur->next;
    }

    if (res == ALLOC_OK && accounted != arena->arena_size) {
        res = ALLOC_ERR_STRUCTURAL_CORRUPTION;
    }
    pthread_mutex_unlock(&arena->lock);
    return res;
}

AllocStats alloc_get_stats(ArenaAllocator *arena) {
    AllocStats st;
    memset(&st, 0, sizeof(st));
    if (arena == NULL || arena->base == NULL || !arena->lock_initialized) {
        return st;
    }
    pthread_mutex_lock(&arena->lock);
    st.arena_bytes = arena->arena_size;
    const BlockHeader *cur = arena->head;
    while (cur != NULL) {
        st.total_blocks++;
        if (cur->is_free) {
            st.free_blocks++;
            st.free_bytes += cur->size;
            if (cur->size > st.largest_free_block) {
                st.largest_free_block = cur->size;
            }
        } else {
            st.used_blocks++;
            st.used_bytes += cur->size;
        }
        cur = cur->next;
    }
    pthread_mutex_unlock(&arena->lock);
    return st;
}
