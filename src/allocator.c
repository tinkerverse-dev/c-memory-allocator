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

static size_t align16(size_t n) {
    if (n == 0U) {
        return 16U;
    }
    return (n + 15U) & ~((size_t)15U);
}

static size_t round_up_page(size_t n) {
    long ps = sysconf(_SC_PAGESIZE);
    size_t page = (ps > 0) ? (size_t)ps : 4096U;
    size_t rem = n % page;
    return (rem == 0U) ? n : (n + (page - rem));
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

static void split_block(BlockHeader *blk, size_t needed_aligned, size_t raw_req) {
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
        write_footer_canary(tail);
    }
    blk->requested_size = raw_req;
    blk->is_free = 0;
    write_footer_canary(blk);
}

static BlockHeader *find_candidate(ArenaAllocator *arena, size_t needed) {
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

static BlockHeader *coalesce(BlockHeader *blk) {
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

int alloc_init(ArenaAllocator *arena, size_t min_bytes, AllocPolicy policy) {
    if (arena == NULL) {
        return -1;
    }
    size_t min_payload = align16(min_bytes < 4096U ? 4096U : min_bytes);
    size_t total = round_up_page(sizeof(BlockHeader) + min_payload + FOOTER_SIZE);
    void *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return -1;
    }

    arena->base = (uint8_t *)mem;
    arena->arena_size = total;
    arena->policy = policy;
    arena->head = (BlockHeader *)mem;
    arena->head->magic = BLOCK_MAGIC;
    arena->head->size = total - sizeof(BlockHeader) - FOOTER_SIZE;
    arena->head->requested_size = 0U;
    arena->head->is_free = 1;
    arena->head->pad0 = 0;
    arena->head->prev = NULL;
    arena->head->next = NULL;
    write_footer_canary(arena->head);
    return 0;
}

void alloc_destroy(ArenaAllocator *arena) {
    if (arena == NULL || arena->base == NULL) {
        return;
    }
    munmap(arena->base, arena->arena_size);
    arena->base = NULL;
    arena->arena_size = 0U;
    arena->head = NULL;
}

void alloc_set_policy(ArenaAllocator *arena, AllocPolicy policy) {
    if (arena != NULL) {
        arena->policy = policy;
    }
}

void *my_malloc(ArenaAllocator *arena, size_t size) {
    if (arena == NULL || arena->base == NULL) {
        return NULL;
    }
    size_t needed = align16(size);
    BlockHeader *cand = find_candidate(arena, needed);
    if (cand == NULL) {
        return NULL;
    }
    split_block(cand, needed, size);
    return payload_ptr(cand);
}

void *my_calloc(ArenaAllocator *arena, size_t nmemb, size_t size) {
    if (nmemb == 0U || size == 0U) {
        return my_malloc(arena, 16U);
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

static BlockHeader *block_from_payload(const ArenaAllocator *arena, void *ptr, AllocStatus *status_out) {
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t start = (uintptr_t)arena->base;
    uintptr_t end = start + arena->arena_size;
    if (p < start + sizeof(BlockHeader) || p >= end) {
        *status_out = ALLOC_ERR_OUT_OF_ARENA;
        return NULL;
    }
    BlockHeader *blk = (BlockHeader *)(((uint8_t *)ptr) - sizeof(BlockHeader));
    if (blk->magic != BLOCK_MAGIC) {
        *status_out = ALLOC_ERR_INVALID_MAGIC;
        return NULL;
    }
    if (!verify_footer_canary(blk)) {
        *status_out = ALLOC_ERR_CANARY_CORRUPTED;
        return NULL;
    }
    if (blk->is_free) {
        *status_out = ALLOC_ERR_DOUBLE_FREE;
        return NULL;
    }
    *status_out = ALLOC_OK;
    return blk;
}

AllocStatus my_free_checked(ArenaAllocator *arena, void *ptr) {
    if (arena == NULL || arena->base == NULL) {
        return ALLOC_ERR_OUT_OF_ARENA;
    }
    if (ptr == NULL) {
        return ALLOC_OK;
    }
    AllocStatus st = ALLOC_OK;
    BlockHeader *blk = block_from_payload(arena, ptr, &st);
    if (blk == NULL) {
        return st;
    }
    blk->is_free = 1;
    coalesce(blk);
    return ALLOC_OK;
}

void my_free(ArenaAllocator *arena, void *ptr) {
    (void)my_free_checked(arena, ptr);
}

void *my_realloc(ArenaAllocator *arena, void *ptr, size_t new_size) {
    if (ptr == NULL) {
        return my_malloc(arena, new_size);
    }
    if (new_size == 0U) {
        my_free(arena, ptr);
        return NULL;
    }
    AllocStatus st = ALLOC_OK;
    BlockHeader *blk = block_from_payload(arena, ptr, &st);
    if (blk == NULL) {
        return NULL;
    }
    size_t needed = align16(new_size);
    if (blk->size >= needed) {
        split_block(blk, needed, new_size);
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
            split_block(blk, needed, new_size);
            return ptr;
        }
    }
    void *next_ptr = my_malloc(arena, new_size);
    if (next_ptr == NULL) {
        return NULL;
    }
    size_t copy_bytes = blk->requested_size < new_size ? blk->requested_size : new_size;
    if (copy_bytes > 0U) {
        memcpy(next_ptr, ptr, copy_bytes);
    }
    my_free(arena, ptr);
    return next_ptr;
}

AllocStatus alloc_validate_heap(const ArenaAllocator *arena) {
    if (arena == NULL || arena->base == NULL) {
        return ALLOC_ERR_OUT_OF_ARENA;
    }
    const BlockHeader *cur = arena->head;
    while (cur != NULL) {
        if (cur->magic != BLOCK_MAGIC) {
            return ALLOC_ERR_INVALID_MAGIC;
        }
        if (!verify_footer_canary(cur)) {
            return ALLOC_ERR_CANARY_CORRUPTED;
        }
        cur = cur->next;
    }
    return ALLOC_OK;
}

AllocStats alloc_get_stats(const ArenaAllocator *arena) {
    AllocStats st;
    memset(&st, 0, sizeof(st));
    if (arena == NULL || arena->base == NULL) {
        return st;
    }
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
    return st;
}
