/* NNBuild's own file, not part of quicly or picotls.
 *
 * MinGW has no posix_memalign(). picotls.c calls it in one place, for a buffer
 * whose cipher asks for aligned memory, and frees that buffer with free().
 * (Its other branch, _aligned_malloc() with _aligned_free(), is for Visual
 * Studio and is switched on by _WINDOWS, which also selects headers that are
 * not here.) Only the "fusion" ciphers ask for alignment, and they are not in
 * this tree: with the minicrypto ciphers the call is never reached.
 *
 * So this stands in for it, for Windows builds only (the makefile includes it
 * ahead of each picotls source file). What it returns can be freed with
 * free(), as picotls will do. It cannot promise an alignment that malloc()
 * does not already give, so it reports "no memory" then, which picotls
 * handles; it never hands out memory that is aligned less than was asked.
 */
#ifndef NNBUILD_WIN32_COMPAT_POSIX_MEMALIGN_H
#define NNBUILD_WIN32_COMPAT_POSIX_MEMALIGN_H

#include <stdint.h>
#include <stdlib.h>

static inline int posix_memalign(void **out, size_t alignment, size_t size)
{
    void *p = malloc(size);

    if (p == NULL)
        return 12; /* ENOMEM */
    if (((uintptr_t)p & (alignment - 1)) != 0) {
        free(p);
        return 12;
    }
    *out = p;
    return 0;
}

#endif
