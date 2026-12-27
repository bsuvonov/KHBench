// SPDX-License-Identifier: GPL-2.0
#pragma once
#include <stdint.h>
#include <string.h>

enum { RESIDENCY_GROUP=16, RESIDENCY_LEVELS=5 };

/* Reproducible within-window permutation. Each density takes a prefix of
 * the same permutation for that group, with rejection of modulo bias. */
static inline uint64_t residency_draw(uint64_t *s)
{
    uint64_t z=(*s+=UINT64_C(0x9e3779b97f4a7c15));
    z=(z^(z>>30))*UINT64_C(0xbf58476d1ce4e5b9);
    z=(z^(z>>27))*UINT64_C(0x94d049bb133111eb);
    return z^(z>>31);
}

static inline void residency_shuffle(unsigned *items,unsigned count,uint64_t *state)
{
    for (unsigned i=count;i>1;i--) {
        uint64_t x;
        do { x=residency_draw(state); } while (x<(-(uint64_t)i)%i);
        unsigned j=x%i,tmp=items[j];
        items[j]=items[i-1];
        items[i-1]=tmp;
    }
}

static inline unsigned residency_mask(const char *pattern,unsigned k,uint64_t *state)
{
    if (k==0 || k==RESIDENCY_GROUP || !strcmp(pattern,"prefix") || !strcmp(pattern,"contiguous"))
        return (1u<<k)-1;
    if (!strcmp(pattern,"center")) return ((1u<<k)-1)<<((RESIDENCY_GROUP-k)/2);
    if (!strcmp(pattern,"suffix")) return ((1u<<k)-1)<<(RESIDENCY_GROUP-k);
    if (!strcmp(pattern,"dispersed")) return k==4 ? 0x1111 : k==8 ? 0x5555 : 0x7777;
    if (strcmp(pattern,"random")) return 0;
    unsigned a[RESIDENCY_GROUP],result=0;
    for (unsigned i=0;i<RESIDENCY_GROUP;i++) a[i]=i;
    residency_shuffle(a,RESIDENCY_GROUP,state);
    for (unsigned i=0;i<k;i++) result|=1u<<a[i];
    return result;
}

static inline int residency_mixed(const char *pattern)
{
    return !strcmp(pattern,"variable") || !strcmp(pattern,"phased");
}

static inline int residency_layout(const char *pattern)
{
    return !strcmp(pattern,"contiguous") || !strcmp(pattern,"dispersed") ||
           !strcmp(pattern,"random") || !strcmp(pattern,"suffix") || !strcmp(pattern,"prefix") ||
           !strcmp(pattern,"center") || residency_mixed(pattern);
}

/* Each triple gets a seeded permutation. Fold a remainder into the last
 * block so Quick and Standard both have one extra half-warm pass. */
static inline unsigned residency_density(uint64_t seed,unsigned pass,unsigned passes)
{
    unsigned first=pass-pass%3;
    if (first && passes-first<3) first-=3;
    unsigned n=passes-first;
    if (n>5) n=3;
    unsigned levels[5]={4,8,12,8,12};
    if (n==1) levels[0]=8;
    if (n==2) levels[1]=12;
    if (n==5) levels[3]=4;
    uint64_t order=(seed^UINT64_C(0x94d049bb133111eb))+first;
    residency_shuffle(levels,n,&order);
    return levels[pass-first];
}

/* Interleave all five densities once per quintet. An incomplete tail takes
 * the next permutation's prefix. Draw within-window positions separately. */
static inline unsigned residency_masks(uint16_t *masks,unsigned groups,
                                       const char *pattern,unsigned k,uint64_t seed)
{
    unsigned levels[RESIDENCY_LEVELS]={0,4,8,12,16}, warm=0;
    uint64_t order=seed^UINT64_C(0xd1b54a32d192ed03);
    uint64_t phase=seed^UINT64_C(0x8cb92baa73d381eb);
    int variable=residency_mixed(pattern);
    for (unsigned i=0;i<groups;i++) {
        if (variable) {
            if (!(i%RESIDENCY_LEVELS)) residency_shuffle(levels,RESIDENCY_LEVELS,&order);
            k=levels[i%RESIDENCY_LEVELS];
        }
        masks[i]=residency_mask(variable?"random":pattern,k,&seed);
        warm+=k;
    }
    if (!strcmp(pattern,"phased")) {
        /* Stable bucket permutation of the exact variable masks, including
         * any incomplete final quintet. At most 4096 groups in the worker. */
        uint16_t ordered[groups];
        unsigned densities[RESIDENCY_LEVELS]={0,4,8,12,16}, next=0;
        residency_shuffle(densities,RESIDENCY_LEVELS,&phase);
        for (unsigned d=0;d<RESIDENCY_LEVELS;d++)
            for (unsigned i=0;i<groups;i++)
                if ((unsigned)__builtin_popcount(masks[i])==densities[d]) ordered[next++]=masks[i];
        memcpy(masks,ordered,groups*sizeof(*masks));
    }
    return warm;
}
