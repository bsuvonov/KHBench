// SPDX-License-Identifier: GPL-2.0
/* Sequential reads with controlled initial page-cache residency. The
 * reader never selects a policy or changes system settings. */
#define _GNU_SOURCE
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/kernel-page-flags.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include "cache_residency.h"
#ifndef NUMPY_READER
#include "run_case.h"
#endif

typedef uint64_t (*reduce_column)(const unsigned char *, unsigned);
static reduce_column reduce;

enum { PAGE=4096, GROUP=RESIDENCY_GROUP, TABLE=512*PAGE };
typedef uint64_t u64;
typedef unsigned char byte;
#define check(e) do { if (!(e)) errx(1, "line %d: %s",__LINE__,#e); } while (0)
#define sys(e) do { if (!(e)) err(1, "line %d: %s",__LINE__,#e); } while (0)

static int pm, kflags, fd;
static int advice;
static byte *warm;
static byte *file, *resident;
static u64 *entries;
static unsigned pages;
static uint16_t *masks;
struct snapshot { unsigned cached, present; };
static struct snapshot *trace;

static u64 now(clockid_t id)
{
    struct timespec ts;
    sys(!clock_gettime(id,&ts));
    return ts.tv_sec*1000000000ull+ts.tv_nsec;
}

static u64 read_bytes(void)
{
    FILE *f=fopen("/proc/self/io","r");
    sys(f);
    char line[128];
    u64 bytes;
    while (fgets(line,sizeof(line),f)) {
        if (sscanf(line,"read_bytes: %" SCNu64,&bytes)==1) {
            sys(!fclose(f));
            return bytes;
        }
    }
    errx(1,"missing task read_bytes");
}

static int wanted(unsigned i)
{
    return (masks[i/GROUP]>>(i%GROUP))&1;
}

static void check_range(unsigned first,unsigned n)
{
    byte *p=file+first*PAGE;
    sys(!mincore(p,(size_t)n*PAGE,resident));
    sys(pread(pm,entries,n*8,((uintptr_t)p/PAGE)*8)==(ssize_t)n*8);
}

static struct snapshot snapshot(unsigned i)
{
    check_range(i/GROUP*GROUP,GROUP);
    struct snapshot s={0};
    for (unsigned j=0;j<GROUP;j++) {
        check(!(entries[j]&(1ull<<62)));
        s.cached|=(unsigned)(resident[j]&1)<<j;
        s.present|=(unsigned)(entries[j]>>63)<<j;
    }
    return s;
}

/* Ext4 can allocate multi-page cache folios during asynchronous
 * readahead. Record their extents instead of calling them order zero. */
static unsigned span[65536];
static unsigned inspect_order(void)
{
    unsigned base=0, start=0;
    u64 prev=0;
    check_range(0,pages);
    for (unsigned i=0;i<pages;i++) {
        u64 bits,pfn=entries[i]&((1ull<<55)-1);
        check((resident[i]&1) && entries[i]>>62==2 && pfn);
        sys(pread(kflags,&bits,8,pfn*8)==8);
        check(!(bits&(1ull<<KPF_HUGE)));
        span[i]=0;
        if (bits&(1ull<<KPF_COMPOUND_TAIL)) {
            check(i && pfn==prev+1 && span[start]);
            span[start]++;
        } else if (bits&(1ull<<KPF_COMPOUND_HEAD)) {
            start=i;
            span[i]=1;
        } else {
            check(!(bits&(1ull<<KPF_THP)));
            base++;
            start=i;
        }
        prev=pfn;
    }
    for (unsigned i=0;i<pages;i++) if (span[i])
        check(span[i]>1 && !(span[i]&(span[i]-1)) && !(i%span[i]) && span[i]<512);
    return base;
}

static void map_file(void)
{
    /* Reopen the same unlinked inode with fresh readahead history. */
    char path[64];
    snprintf(path,sizeof(path),"/proc/self/fd/%d",fd);
    int reader=open(path,O_RDONLY|O_CLOEXEC);
    sys(reader>=0);
    sys(mmap(file,pages*PAGE,PROT_READ,MAP_SHARED|MAP_FIXED,reader,0)==file);
    sys(!close(reader));
    sys(!madvise(file,pages*PAGE,advice));
}

static void clear_ptes(void)
{
    sys(mmap(file,pages*PAGE,PROT_NONE,MAP_ANONYMOUS|MAP_PRIVATE|MAP_FIXED,-1,0)==file);
}

static unsigned prepare(const char *pattern,unsigned k,u64 seed)
{
    check(k<=GROUP && k%4==0);
    check(residency_layout(pattern));
    if (residency_mixed(pattern)) check(k==0 && pages/GROUP>=RESIDENCY_LEVELS);
    unsigned wanted_total=residency_masks(masks,pages/GROUP,pattern,k,seed);
    /* Remove any old readahead markers, then read all clean pages in
     * one explicit request on the preparation descriptor. */
    check(!posix_fadvise(fd,0,0,POSIX_FADV_DONTNEED));
    map_file();
    check_range(0,pages);
    for (unsigned i=0;i<pages;i++) check(!(resident[i]&1));
    clear_ptes();
    sys(pread(fd,warm,pages*PAGE,0)==(ssize_t)(pages*PAGE));
    map_file();
    for (unsigned i=0;i<pages;i++) check(file[i*PAGE]==1+i%251);
    check(inspect_order()==pages);
    clear_ptes();
    unsigned removed=0;
    for (unsigned i=0;i<pages;) {
        if (wanted(i)) { i++; continue; }
        unsigned first=i++;
        while (i<pages && !wanted(i)) i++;
        int rc=posix_fadvise(fd,first*PAGE,(i-first)*PAGE,POSIX_FADV_DONTNEED);
        if (rc) errx(1,"fadvise: %s",strerror(rc));
        removed+=i-first;
    }
    map_file();
    check_range(0,pages);
    for (unsigned i=0;i<pages;i++) {
        if ((resident[i]&1)!=wanted(i))
            errx(1,"unexpected cache residency at %u (expected %d)",i,wanted(i));
        check(!(entries[i]>>62));
    }
    check(pages-removed==wanted_total);
    return removed;
}

static u64 demand_range(const byte *base,unsigned count)
{
    if (reduce) return reduce(base,count);
    const volatile byte *p=base;
    u64 answer=0;
    for (unsigned i=0;i<count;i++) answer+=p[i*PAGE];
    return answer;
}

static void scan(unsigned diagnostic,u64 expected)
{
    struct rusage a,b;
    static u64 window_cpu[65536/GROUP];
    u64 sum=0,prior=read_bytes();
    sys(!getrusage(RUSAGE_THREAD,&a));
    u64 cpu=now(CLOCK_THREAD_CPUTIME_ID),elapsed=now(CLOCK_MONOTONIC_RAW);
    if (diagnostic==2) {
        for (unsigned i=0;i<pages;i+=GROUP) {
            u64 start=now(CLOCK_THREAD_CPUTIME_ID);
            sum+=demand_range(file+i*PAGE,GROUP);
            window_cpu[i/GROUP]=now(CLOCK_THREAD_CPUTIME_ID)-start;
        }
    } else if (diagnostic && !reduce) {
        for (unsigned i=0;i<pages;i++) {
            trace[2*i]=snapshot(i);
            sum+=*(volatile byte *)(file+i*PAGE);
            trace[2*i+1]=snapshot(i);
        }
    } else {
        sum=demand_range(file,pages);
    }
    elapsed=now(CLOCK_MONOTONIC_RAW)-elapsed;
    cpu=now(CLOCK_THREAD_CPUTIME_ID)-cpu;
    sys(!getrusage(RUSAGE_THREAD,&b));
    u64 input=read_bytes()-prior;
    check(sum==expected && cpu && elapsed);
    unsigned order0=inspect_order();
    check(advice==MADV_NORMAL || order0==pages);
    clear_ptes();
    printf("{\"cpu_ns\":%" PRIu64 ",\"elapsed_ns\":%" PRIu64 ",\"minor\":%ld,\"major\":%ld,"
           "\"read_bytes\":%" PRIu64 ",\"inblock\":%ld,\"nvcsw\":%ld,\"nivcsw\":%ld,"
           "\"checksum\":%" PRIu64 ",\"final_mapped_order0\":%u",
           cpu,elapsed,b.ru_minflt-a.ru_minflt,b.ru_majflt-a.ru_majflt,input,
           b.ru_inblock-a.ru_inblock,b.ru_nvcsw-a.ru_nvcsw,b.ru_nivcsw-a.ru_nivcsw,sum,order0);
    printf(",\"large\":[");
    int first=1;
    for (unsigned i=0;i<pages;i++) if (span[i]) {
        printf("%s[%u,%u]",first?"":",",i,span[i]);
        first=0;
    }
    printf("]");
    if (diagnostic==2) {
        printf(",\"window_cpu_ns\":[");
        for (unsigned i=0;i<pages/GROUP;i++) printf("%s%" PRIu64,i?",":"",window_cpu[i]);
        printf("]");
    } else if (diagnostic && !reduce) {
        printf(",\"snapshots\":[");
        for (unsigned i=0;i<pages;i++)
            printf("%s[%u,%u,%u,%u]",i?",":"",trace[2*i].cached,trace[2*i].present,
                   trace[2*i+1].cached,trace[2*i+1].present);
        printf("]");
    }
    puts("}");
}

int residency_reader(const char *path,unsigned count,unsigned core,reduce_column callback,const char *mode)
{
    /* The public runner passes the advice explicitly. Older standalone studies
     * use a private environment setting or omit advice for MADV_RANDOM. */
    if (!mode) mode=getenv("HB_READER_ADVICE");
    check(!mode || !strcmp(mode,"random") || !strcmp(mode,"normal"));
    advice=mode && !strcmp(mode,"normal") ? MADV_NORMAL : MADV_RANDOM;
    pages=count;
    reduce=callback;
    check(core<CPU_SETSIZE && pages>=16 && pages<=65536 && !(pages%GROUP));
    check(sysconf(_SC_PAGESIZE)==PAGE);
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    CPU_SET(core,&cpus);
    sys(!sched_setaffinity(0,sizeof(cpus),&cpus));
    sys(!prctl(PR_SET_THP_DISABLE,1,0,0,0));
    setvbuf(stdout,NULL,_IOLBF,0);
    pm=open("/proc/self/pagemap",O_RDONLY);
    kflags=open("/proc/kpageflags",O_RDONLY);
    sys(pm>=0 && kflags>=0);
    fd=open(path,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    sys(fd>=0 && !unlink(path));
    resident=calloc(pages,1);
    entries=calloc(pages,sizeof(*entries));
    masks=calloc(pages/GROUP,sizeof(*masks));
    trace=malloc(2*pages*sizeof(*trace));
    sys(resident && entries && masks && trace);
    memset(trace,1,2*pages*sizeof(*trace));
    byte *space=mmap(NULL,pages*PAGE+TABLE,PROT_NONE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    sys(space!=MAP_FAILED);
    file=(byte *)(((uintptr_t)space+TABLE-1)&~((uintptr_t)TABLE-1));
    byte data[PAGE]={0};
    u64 expected=0;
    for (unsigned i=0;i<pages;i++) {
        expected+=(data[0]=1+i%251);
        sys(pwrite(fd,data,PAGE,i*PAGE)==PAGE);
    }
    sys(!fsync(fd));
    warm=malloc(pages*PAGE);
    sys(warm!=NULL);
    check(!posix_fadvise(fd,0,0,POSIX_FADV_RANDOM));
    map_file();
    for (int n=0;n<(reduce ? 8 : 1);n++) check(demand_range(file,pages)==expected);
    check(inspect_order()==pages);
    clear_ptes();
    (void)now(CLOCK_THREAD_CPUTIME_ID);
    (void)now(CLOCK_MONOTONIC_RAW);
    (void)read_bytes();
    printf("{\"pid\":%d,\"cpu\":%d,\"pages\":%u,\"base\":%" PRIuPTR,getpid(),sched_getcpu(),pages,(uintptr_t)file);
    if (mode) printf(",\"advice\":\"%s\"",mode);
    puts("}");
    unsigned k, diagnostic;
    char pattern[32],go[8];
    u64 seed;
    while (scanf("%31s%u%" SCNu64 "%u",pattern,&k,&seed,&diagnostic)==4) {
        check(diagnostic<=2);
        unsigned removed=prepare(pattern,k,seed);
        printf("{\"resident\":%u,\"present\":0,\"mask\":\"",pages-removed);
        for (unsigned i=0;i<pages/GROUP;i++) printf("%04x",masks[i]);
        puts("\"}");
        check(scanf("%7s",go)==1 && !strcmp(go,"go"));
        scan(diagnostic,expected);
    }
    sys(!munmap(space,pages*PAGE+TABLE));
    close(fd);
    close(pm);
    close(kflags);
    free(warm);
    free(trace);
    free(masks);
    free(resident);
    free(entries);
    return 0;
}

#ifndef NUMPY_READER
int main(int argc,char **argv)
{
    if (argc>1 && !strcmp(argv[1],"run")) {
        int named=argc>2 && argv[2][0]!='-';
        run_catalog_case(argc,argv,2+named,"do_fault_around","partial_cache_residency",
                         named ? argv[2] : "random_residency");
    }
    if (argc!=4 && argc!=5) errx(1,"usage: %s FILE PAGES CPU [random|normal]",argv[0]);
    char *end;
    unsigned long count=strtoul(argv[2],&end,10);
    check(!*end && count<=65536);
    unsigned long core=strtoul(argv[3],&end,10);
    check(!*end && core<CPU_SETSIZE);
    return residency_reader(argv[1],count,core,NULL,argv[4]);
}
#endif
