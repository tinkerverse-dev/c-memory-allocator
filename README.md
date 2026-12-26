# c-memory-allocator

[![CI](https://github.com/tinkerverse-dev/c-memory-allocator/actions/workflows/ci.yml/badge.svg)](https://github.com/tinkerverse-dev/c-memory-allocator/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

A POSIX `mmap()`-backed heap memory allocator written in C11 with zero external dependencies. It reserves page-rounded virtual memory arenas directly from the operating system, manages a doubly-linked block list with 16-byte aligned payloads, detects buffer overflows and invalid frees through magic headers and footer canaries, supports bidirectional coalescing and in-place `my_realloc` growth, and synchronizes concurrent callers with a per-arena `pthread_mutex_t`.

## Arena and Block Layout

```text
  mmap() page-rounded arena (arena->base ... arena->base + arena->arena_size)
  +--------------------------------------------------------------------------+
  | BlockHeader (48B) | Aligned Payload (N * 16B) | Footer Canary (16B)      |
  | magic, size, req, | returned to caller        | 0xDEADC0DECAFEBABE       |
  | is_free, prev/nxt | 16-byte aligned address   | trailing overflow guard  |
  +-------------------+---------------------------+--------------------------+
                                     |
                                     v next contiguous BlockHeader
  +--------------------------------------------------------------------------+
  | BlockHeader (48B) | Free Payload ...          | Footer Canary (16B)      |
  +--------------------------------------------------------------------------+
```

## Capabilities and Safety Checks

| Feature | Implementation Detail |
| --- | --- |
| Backing store | Anonymous private `mmap()` rounded up to `sysconf(_SC_PAGESIZE)` and released via `munmap()` |
| Alignment | Compile-time `_Static_assert(sizeof(BlockHeader) % 16U == 0U)` and 16-byte payload alignment with `SIZE_MAX` overflow checks |
| Placement policies | `ALLOC_FIRST_FIT`, `ALLOC_BEST_FIT`, and `ALLOC_WORST_FIT`, switchable at runtime via `alloc_set_policy()` |
| Splitting & coalescing | Splits free blocks when remainder fits `BlockHeader + FOOTER_SIZE + 16B`; coalesces forward, backward, and on `my_realloc` shrink |
| Reallocation & zeroing | `my_calloc()` checks `nmemb * size` overflow and zeroes memory; `my_realloc()` shrinks, grows in place into a free right neighbor, or relocates while preserving the old block on OOM |
| Heap validation | `my_free_checked()` and `alloc_validate_heap()` catch `ALLOC_ERR_OUT_OF_ARENA`, `ALLOC_ERR_INVALID_MAGIC` (including unaligned and forged interior pointers), `ALLOC_ERR_DOUBLE_FREE`, `ALLOC_ERR_CANARY_CORRUPTED`, and `ALLOC_ERR_STRUCTURAL_CORRUPTION` |
| Concurrency | Per-arena `pthread_mutex_t` protecting allocation, free, realloc, stats, and heap validation |

## Build and Test

```sh
make all
make test
make sanitize
make clean
```

Sample demo output (`./build/allocator_demo`):

```text
msg='mmap arena active' used_blocks=1 free_bytes=81728
```

`make test` executes 7 test suites covering arena lifecycle and `SIZE_MAX` overflow guards, alignment and 3-way coalescing, placement policies (open-tail and pinned-tail holes), `my_calloc` and `my_realloc` edge cases, pointer/canary safety checks, checkerboard fragmentation stress, and 4-thread concurrent stress. `make sanitize` runs the full suite with AddressSanitizer and UndefinedBehaviorSanitizer.

## Design Trade-Offs and Scope

- Single fixed-size arena per `ArenaAllocator`: simplifies deterministic bounds validation and fragmentation testing; arenas do not chain additional `mmap()` regions after exhaustion.
- Linear free-list traversal (`O(n)` blocks): `find_candidate_unlocked()` and `block_from_payload_unlocked()` walk the arena list to prioritize simplicity and strong pointer validation over segregated size-class bins (`O(1)`).
- Coarse-grained arena mutex: a single `pthread_mutex_t` per arena guarantees thread safety without per-thread caches (`tcache`) or lock-free atomics.

## References

- Marwan Burelle, *Write a Malloc* / *Malloc is not magic*
- Doug Lea, *A Memory Allocator* (`dlmalloc` boundary tags and coalescing invariants)

## License

MIT
