#ifndef HEURBENCH_ORDER_FINGERPRINT_H
#define HEURBENCH_ORDER_FINGERPRINT_H

#include <stdint.h>

#define ORDER_FINGERPRINT_INITIAL UINT64_C(14695981039346656037)

static inline uint32_t xorshift32(uint32_t *state)
{
    uint32_t x=*state;
    x^=x<<13;
    x^=x>>17;
    x^=x<<5;
    *state=x;
    return x;
}

/* A coprime step visits each of the count pages or extents exactly once. */
static inline uint64_t page_permutation_step(uint64_t count)
{
    if (count<2) return 0;
    for (uint64_t step=32771;;step+=2) {
        uint64_t a=step,b=count;
        while (b) {
            uint64_t rest=a%b;
            a=b;
            b=rest;
        }
        if (a==1) return step%count;
    }
}

/* Mix numeric IDs, so their byte order and native word size do not enter the result. */
static inline uint64_t order_fingerprint_add(uint64_t fingerprint, uint64_t id)
{
    return (fingerprint ^ id) * UINT64_C(1099511628211);
}

#endif
