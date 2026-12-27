#ifndef HB_PTE_READER_CONFIG_H
#define HB_PTE_READER_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { PTE_TABLE_PAGES = 512, PTE_MAX_READERS = 8, PTE_MAX_REGIONS = 128 };
enum { PTE_WINDOW = 16, PTE_HOLE_START = 8, PTE_HOLES = 4 };

struct pte_reader_config {
    unsigned dense, sparse, sparse_vma_pages;
    const char *arrival;
    uint64_t stagger_ns;
    const char *stagger_order;
    uint32_t stagger_seed;
    bool holes;
};

static inline bool pte_reader_config_valid(struct pte_reader_config c, bool sqlite)
{
    unsigned readers = c.dense + c.sparse;
    if (!c.dense || c.dense > PTE_MAX_READERS || c.sparse > PTE_MAX_READERS ||
        readers < 2 || readers > PTE_MAX_READERS || (readers & (readers - 1)) ||
        c.sparse_vma_pages > 1 || (!c.sparse && c.sparse_vma_pages))
        return false;
    /* Four 128-page SQLite images share one 512-entry table. */
    if (sqlite && readers != 4)
        return false;
    if (c.holes && (sqlite || c.dense != 4 || c.sparse || strcmp(c.arrival,"synchronized")))
        return false;
    if (!strcmp(c.arrival, "staggered")) {
        if (!c.stagger_ns || c.stagger_ns > 100000) return false;
        if (!c.stagger_order) return !c.stagger_seed; /* Original dense-first archives. */
        return (!strcmp(c.stagger_order, "balanced") && c.stagger_seed) ||
               ((!strcmp(c.stagger_order, "dense_first") ||
                 !strcmp(c.stagger_order, "sparse_first")) && !c.stagger_seed);
    }
    return !c.stagger_ns && !c.stagger_order && !c.stagger_seed &&
                           (!strcmp(c.arrival, "synchronized") ||
                            !strcmp(c.arrival, "free_running"));
}

static inline void pte_permutation(uint8_t *p, unsigned n, uint32_t *seed)
{
    for (unsigned i = 0; i < n; i++) p[i] = i;
    for (unsigned i = n; i > 1; i--) {
        uint32_t x = *seed;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        *seed = x;
        unsigned j = ((uint64_t)x * i) >> 32;
        uint8_t tmp = p[i-1];
        p[i-1] = p[j];
        p[j] = tmp;
    }
}

/* Shuffle roles and cyclic shifts separately. Every complete group of n
 * regions gives every role each start rank once, independently of CPU pinning. */
static inline void pte_start_ranks(struct pte_reader_config c, unsigned regions,
                                   uint8_t ranks[PTE_MAX_READERS][PTE_MAX_REGIONS])
{
    unsigned n = c.dense + c.sparse;
    uint8_t roles[PTE_MAX_READERS], shifts[PTE_MAX_READERS];
    unsigned first = c.stagger_order && !strcmp(c.stagger_order, "sparse_first") ? c.sparse : 0;
    for (unsigned r = 0; r < regions; r++) {
        if (c.stagger_seed && !(r % n)) {
            pte_permutation(roles, n, &c.stagger_seed);
            pte_permutation(shifts, n, &c.stagger_seed);
        }
        for (unsigned t = 0; t < n; t++)
            ranks[t][r] = c.stagger_seed ? (roles[t] + shifts[r % n]) % n : (t + first) % n;
    }
}

#endif
