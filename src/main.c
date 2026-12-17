#include "allocator.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    ArenaAllocator arena;
    if (alloc_init(&arena, 65536U, ALLOC_BEST_FIT) != 0) {
        fprintf(stderr, "alloc_init failed\n");
        return 1;
    }

    char *msg = (char *)my_malloc(&arena, 64U);
    if (msg == NULL) {
        alloc_destroy(&arena);
        return 1;
    }
    snprintf(msg, 64U, "mmap arena active");
    AllocStats stats = alloc_get_stats(&arena);
    printf("msg='%s' used_blocks=%zu free_bytes=%zu\n", msg, stats.used_blocks, stats.free_bytes);

    my_free(&arena, msg);
    alloc_destroy(&arena);
    return 0;
}
