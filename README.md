# c-memory-allocator

An `mmap()`-backed custom heap memory allocator implemented in C11. It allocates virtual memory arenas from the operating system via POSIX `mmap` and releases them via `munmap`, maintaining doubly-linked block headers, 16-byte payload alignment, trailing footer canaries, forward and backward coalescing, in-place `my_realloc` expansion, and configurable placement strategies.

## Features

- Arena backing using `mmap()` / `munmap()` with automatic size rounding
- 16-byte aligned payloads with `48`-byte headers and `16`-byte footer canaries
- Detection of buffer overflows (`ALLOC_ERR_CANARY_CORRUPTED`), double-free (`ALLOC_ERR_DOUBLE_FREE`), and foreign pointers (`ALLOC_ERR_OUT_OF_ARENA`)
- Block splitting and bi-directional (forward and backward) coalescing
- Placement policies: `ALLOC_FIRST_FIT`, `ALLOC_BEST_FIT`, and `ALLOC_WORST_FIT`
- In-place `my_realloc` growth into adjacent free blocks, `my_calloc`, and live heap statistics

## Build and Test

```sh
make all
make test
make sanitize
make clean
```

## License

MIT
