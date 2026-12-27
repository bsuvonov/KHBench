/* A warm-cache, paired test of file faults sharing one PTE table.
 * x86-64, 4 KiB pages. No policy selection in the reader. */
#define _GNU_SOURCE
#include <err.h>
#include <fcntl.h>
#include <linux/kernel-page-flags.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sys/prctl.h>
#include "pte_reader_config.h"
#include "run_case.h"

enum { PAGE=4096, TABLE=PTE_TABLE_PAGES, PMD=PAGE*TABLE,
       LANES=16, REGIONS=PTE_MAX_REGIONS };
typedef uint64_t u64;
typedef unsigned char byte;
#define check(test) do { if (!(test)) errx(1,"line %d: %s",__LINE__,#test); } while (0)
#define sys(test) do { if (!(test)) err(1,"line %d: %s",__LINE__,#test); } while (0)

struct worker {
    unsigned lane, tid;
    byte *slice[2][REGIONS];
    u64 start[REGIONS], end[REGIONS];
    u64 cpu, all_cpu, checksum, minor, major, input, switches;
} __attribute__((aligned(128)));

static struct worker workers[LANES];
static struct gate { atomic_uint epoch; } __attribute__((aligned(128))) gates[LANES];
static pthread_barrier_t begin, done;
static int pagemap, layout, sync_each, quit;
static unsigned lanes, regions;
static byte *base[2];
struct demand {
    unsigned vma, start, count;
};
static struct demand access_plan[LANES];
static unsigned capacity, width=1, latency, rotation, extended, split_solo;
static unsigned role_mode, sparse_width, first_width;
static u64 samples[LANES][REGIONS*TABLE];
static struct pte_reader_config config={.dense=3,.sparse=1,.arrival="synchronized"};
static uint8_t ranks[PTE_MAX_READERS][PTE_MAX_REGIONS];
static atomic_uint stagger_epoch;
static u64 release_ns;

/* Public native runs observe actual PTEs without predicting a width. */
static int paired;
static unsigned cpus[PTE_MAX_READERS], mapped[PTE_MAX_READERS], overlaps;
static unsigned initial[PTE_MAX_READERS];
#ifdef HB_SQLITE
#include "../applications/sqlite/pte_shards.h"
#define CASE_NAME "sqlite_shards"
#else
#define CASE_NAME "mixed_readers"
#endif

static unsigned worker_cpu(unsigned lane)
{
    if (paired) return cpus[lane];
    return lane<8 ? 1+2*lane : 2*(lane-8);
}

static unsigned role_width(unsigned role)
{
    return role_mode && role+1==lanes ? sparse_width : width;
}

static unsigned nfaults(unsigned role)
{
    unsigned width=role_width(role);
    struct demand d=access_plan[role];
    if (first_width && role+1<lanes) return 2*regions;
    return regions*((d.start+d.count-1)/width-d.start/width+1);
}

static void pin(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu,&set);
    sys(!sched_setaffinity(0,sizeof(set),&set));
    check(sched_getcpu()==cpu);
}

static inline u64 ns(clockid_t clock)
{
    struct timespec t;
    sys(!clock_gettime(clock,&t));
    return t.tv_sec*1000000000ull+t.tv_nsec;
}

static u64 pte_kib(void)
{
    char line[256];
    unsigned long value=0;
    FILE *f=fopen("/proc/self/status","r");
    sys(f);
    while (fgets(line,sizeof(line),f))
        if (sscanf(line,"VmPTE: %lu kB",&value)==1) break;
    fclose(f);
    check(value);
    return value;
}

static void entries(byte *p,u64 *v,unsigned count)
{
    sys(pread(pagemap,v,count*8,((uintptr_t)p/PAGE)*8)==count*8);
}

static byte value(unsigned page)
{
#ifdef HB_SQLITE
    return image[(page%128)*PAGE];
#else
    return 1+page%251;
#endif
}

static int prepare(const char *path)
{
    int fd=open(path,O_CREAT|O_EXCL|O_RDWR|O_CLOEXEC,0600);
    sys(fd>=0);
    sys(!unlink(path));
    unsigned pages=lanes*regions*capacity;
#ifdef HB_SQLITE
    create_image();
#else
    byte data[PAGE]={0};
#endif
    for (unsigned i=0;i<pages;i++) {
#ifdef HB_SQLITE
        byte *data=image+(i%128)*PAGE;
#else
        data[0]=value(i);
#endif
        sys(pwrite(fd,data,PAGE,(off_t)i*PAGE)==PAGE);
    }
    sys(!fsync(fd));
    int flags=open("/proc/kpageflags",O_RDONLY);
    sys(flags>=0);
    byte *p=mmap(NULL,(size_t)pages*PAGE,PROT_READ,MAP_SHARED,fd,0);
    sys(p!=MAP_FAILED);
    sys(!madvise(p,(size_t)pages*PAGE,MADV_RANDOM));
    const u64 huge=(1ull<<KPF_COMPOUND_HEAD)|(1ull<<KPF_COMPOUND_TAIL)|
                   (1ull<<KPF_HUGE)|(1ull<<KPF_THP);
    for (unsigned i=0;i<pages;i+=capacity) {
        u64 v[TABLE];
        for (unsigned j=0;j<capacity;j++)
            check(*(volatile byte *)(p+(i+j)*PAGE)==value(i+j));
        entries(p+i*PAGE,v,capacity);
        for (unsigned j=0;j<capacity;j++) {
            u64 f,pfn=v[j]&((1ull<<55)-1);
            check((v[j]>>63)&&pfn);
            sys(pread(flags,&f,8,pfn*8)==8);
            check(!(f&huge));
        }
    }
    sys(!munmap(p,(size_t)pages*PAGE));
    close(flags);
    return fd;
}

/* Populate through ordinary reads, then remove the same four translations
 * from every window. No preparation loads run on the reader threads. */
static void prepare_holes(int n)
{
    for (unsigned t=0;t<lanes;t++) for (unsigned r=0;r<regions;r++) {
        byte *p=workers[t].slice[n][r];
        unsigned offset=(t*regions+r)*capacity;
        for (unsigned j=0;j<capacity;j++)
            check(*(volatile byte *)(p+j*PAGE)==value(offset+j));
        for (unsigned j=PTE_HOLE_START;j<capacity;j+=PTE_WINDOW)
            sys(!madvise(p+j*PAGE,PTE_HOLES*PAGE,MADV_DONTNEED));
    }
}

enum { EMPTY, READ, PARTIAL };
static void inspect(int n,int state)
{
    bool present=state==READ;
    if (state==PARTIAL) memset(initial,0,sizeof(initial));
    if (paired) memset(mapped,0,sizeof(mapped));
    for (unsigned t=0;t<lanes;t++) for (unsigned r=0;r<regions;r++) {
        unsigned width=role_width(t);
        struct demand d=access_plan[t];
        byte *p=workers[t].slice[n][r],res[TABLE];
        u64 v[TABLE];
        sys(!mincore(p,d.vma*PAGE,res));
        entries(p,v,d.vma);
        for (unsigned j=0;j<d.vma;j++) {
            if (state==PARTIAL) {
                unsigned slot=j%PTE_WINDOW;
                bool expected=slot<PTE_HOLE_START || slot>=PTE_HOLE_START+PTE_HOLES;
                check((res[j]&1) && (v[j]>>62)==(expected ? 2u : 0u));
                initial[t]+=v[j]>>63;
                continue;
            }
            if (paired && present) {
                check((res[j]&1) && !(v[j]&(1ull<<62)));
                unsigned have=v[j]>>63;
                mapped[t]+=have;
#ifdef HB_SQLITE
                if (j>=1 && (t<config.dense || j<=2)) check(have);
                if (t>=config.dense && config.sparse_vma_pages && j>=3) check(!have);
#else
                if (j<d.count) check(have);
#endif
                continue;
            }
            unsigned mapped=present && j/width>=d.start/width &&
                            j/width<=(d.start+d.count-1)/width;
            check((res[j]&1)&&((v[j]>>62)==mapped*2));
        }
    }
}

static void clear(int n)
{
    /* Two sub-PMD zaps also keep a full 512-entry table allocated. */
    for (unsigned r=0;r<regions;r++) for (unsigned t=0;t<lanes;t++) {
        byte *p=workers[t].slice[n][r];
        unsigned span=access_plan[t].vma*PAGE;
        if (span==PMD) {
            sys(!madvise(p+PMD/2,PMD/2,MADV_DONTNEED));
            span=PMD/2;
        }
        sys(!madvise(p,span,MADV_DONTNEED));
    }
}

static void create_layout(int fd,int n)
{
    size_t len=((size_t)regions*lanes+2)*PMD;
    byte *space=mmap(NULL,len,PROT_NONE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    sys(space!=MAP_FAILED);
    base[n]=(byte *)(((uintptr_t)space+PMD-1)&~((uintptr_t)PMD-1));
    for (unsigned r=0;r<regions;r++) for (unsigned t=0;t<lanes;t++) {
        size_t table=r*lanes+(n?t:0);
        byte *p=base[n]+table*PMD+t*(TABLE/lanes)*PAGE;
        unsigned offset=(t*regions+r)*capacity;
        size_t span=access_plan[t].vma*PAGE;
        sys(mmap(p,span,PROT_READ,MAP_SHARED|MAP_FIXED,fd,(off_t)offset*PAGE)==p);
        sys(!madvise(p,span,MADV_RANDOM));
        /* A full-table single-lane file otherwise merges across PMDs.
         * Retain the original addresses and separate VMAs for the lock observer. */
        if (split_solo && (r&1))
            sys(!madvise(p,span,MADV_DONTDUMP));
        workers[t].slice[n][r]=p;
#ifdef HB_SQLITE
        if (t>=config.dense && config.sparse_vma_pages) {
            /* Keep the complete deserialized database accessible. Split the
             * header, root and first leaf into one-page VMAs. MADV_DONTDUMP
             * changes only core dump inclusion, preserving MADV_RANDOM. */
            sys(!madvise(p,PAGE,MADV_DONTDUMP));
            sys(!madvise(p+2*PAGE,PAGE,MADV_DONTDUMP));
        }
        prepare_query(n,t,r,p);
#endif
        check(*(volatile byte *)p==value(offset));
    }
    u64 allocated=pte_kib();
    clear(n);
    inspect(n,EMPTY);
    check(allocated==pte_kib());
}

static inline void relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}

static inline void barrier(unsigned lane,unsigned epoch)
{
    if (lanes==1) return;
    atomic_store_explicit(&gates[lane].epoch,epoch,memory_order_release);
    for (unsigned j=0;j<lanes;j++)
        while (atomic_load_explicit(&gates[j].epoch,memory_order_acquire)<epoch)
            relax();
}

static void stagger(unsigned lane,unsigned rank,unsigned epoch)
{
    if (lane==0) {
        release_ns=ns(CLOCK_MONOTONIC_RAW);
        atomic_store_explicit(&stagger_epoch,epoch,memory_order_release);
    }
    while (atomic_load_explicit(&stagger_epoch,memory_order_acquire)<epoch)
        relax();
    /* The next region's barrier ensures all readers have used this epoch. */
    u64 deadline=release_ns+rank*config.stagger_ns;
    while (ns(CLOCK_MONOTONIC_RAW)<deadline)
        relax();
}

static void *reader(void *arg)
{
    struct worker *w=arg;
    struct rusage a,b;
    unsigned epoch=0;
    pin(worker_cpu(w->lane));
    w->tid=gettid();
    (void)ns(CLOCK_THREAD_CPUTIME_ID);
    (void)ns(CLOCK_MONOTONIC_RAW);
    sys(!getrusage(RUSAGE_THREAD,&a));
    sys(!getrusage(RUSAGE_THREAD,&b));
    if (role_mode || paired) pthread_barrier_wait(&done);
    for (;;) {
        pthread_barrier_wait(&begin);
        if (quit) return NULL;
        unsigned step=sync_each?1:regions;
        u64 cpu=0,sum=0;
        unsigned role=(w->lane+rotation)%lanes;
        unsigned seen=0;
        bool measure=paired && latency && (!config.sparse || role>=config.dense);
        bool record_regions=paired && !sync_each;
#ifndef HB_SQLITE
        unsigned width=role_width(role);
        struct demand d=access_plan[role];
        unsigned end=d.start+d.count;
        byte **slices=workers[role].slice[layout];
#endif
        sys(!getrusage(RUSAGE_THREAD,&a));
        barrier(w->lane,++epoch);
        u64 all=ns(CLOCK_THREAD_CPUTIME_ID);
        for (unsigned r=0;r<regions;r+=step) {
            if (r) barrier(w->lane,++epoch);
            if (config.stagger_ns) stagger(w->lane,ranks[role][r],epoch);
            u64 c=ns(CLOCK_THREAD_CPUTIME_ID);
            if (!record_regions) w->start[r]=ns(CLOCK_MONOTONIC_RAW);
            for (unsigned i=r;i<r+step;i++) {
                if (record_regions) w->start[i]=ns(CLOCK_MONOTONIC_RAW);
#ifdef HB_SQLITE
                u64 stamp=measure ? ns(CLOCK_MONOTONIC_RAW) : 0;
                sum+=read_query(layout,role,i);
                if (measure) samples[role][seen++]=ns(CLOCK_MONOTONIC_RAW)-stamp;
#else
                volatile byte *p=slices[i];
                if (measure) {
                    unsigned first=config.holes ? PTE_HOLE_START : d.start;
                    for (unsigned j=d.start;j<first;j++) sum+=p[j*PAGE];
                    u64 stamp=ns(CLOCK_MONOTONIC_RAW);
                    sum+=p[first*PAGE];
                    samples[role][seen++]=ns(CLOCK_MONOTONIC_RAW)-stamp;
                    for (unsigned j=first+1;j<end;j++) sum+=p[j*PAGE];
                } else if (!latency || paired) {
                    for (unsigned j=d.start;j<end;j++) sum+=p[j*PAGE];
                } else {
                    /* Only time the first load in each previously absent window.
                     * The coordinator verifies every PTE and per-thread count. */
                    for (unsigned j=d.start;j<end;) {
                        u64 start=ns(CLOCK_MONOTONIC_RAW);
                        sum+=p[j*PAGE];
                        samples[role][seen++]=ns(CLOCK_MONOTONIC_RAW)-start;
                        unsigned next=(!j && first_width && role+1<lanes) ? first_width : (j/width+1)*width;
                        for (++j;j<end && j<next;j++) sum+=p[j*PAGE];
                    }
                }
#endif
                if (record_regions) w->end[i]=ns(CLOCK_MONOTONIC_RAW);
            }
            if (!record_regions) w->end[r]=ns(CLOCK_MONOTONIC_RAW);
            cpu+=ns(CLOCK_THREAD_CPUTIME_ID)-c;
        }
        w->all_cpu=ns(CLOCK_THREAD_CPUTIME_ID)-all;
        sys(!getrusage(RUSAGE_THREAD,&b));
        w->cpu=cpu;
        w->checksum=sum;
        w->minor=b.ru_minflt-a.ru_minflt;
        w->major=b.ru_majflt-a.ru_majflt;
        w->input=b.ru_inblock-a.ru_inblock;
        w->switches=b.ru_nivcsw-a.ru_nivcsw;
        check(sched_getcpu()==(int)worker_cpu(w->lane));
        check(!latency || seen==(paired ? (measure ? regions : 0) : nfaults(role)));
        pthread_barrier_wait(&done);
    }
}

static bool overlapping(unsigned region)
{
    unsigned first=config.sparse ? config.dense : 0;
    for (unsigned j=first;j<lanes;j++) {
        struct worker *a=&workers[(j+lanes-rotation)%lanes];
        unsigned limit=config.sparse ? config.dense : j;
        for (unsigned k=0;k<limit;k++) {
            struct worker *b=&workers[(k+lanes-rotation)%lanes];
            if (a->start[region]<b->end[region] && b->start[region]<a->end[region])
                return true;
        }
    }
    return false;
}

static void run_once(u64 expected)
{
    unsigned step=sync_each || paired ? 1 : regions;
#ifdef HB_SQLITE
    for (unsigned t=0;t<4;t++) for (unsigned r=0;r<regions;r++)
        check(sqlite3_db_release_memory(sqlite3_db_handle(queries[layout][t][r]))==SQLITE_OK);
#endif
    if (config.holes) prepare_holes(layout);
    inspect(layout,config.holes ? PARTIAL : EMPTY);
    overlaps=0;
    u64 before=pte_kib();
    pthread_barrier_wait(&begin);
    pthread_barrier_wait(&done);
    u64 after=pte_kib();
    inspect(layout,READ);
    clear(layout);
    u64 reset=pte_kib();
    check(before==after && before==reset);
    u64 cpu=0,all_cpu=0,minor=0,major=0,input=0,sum=0,switches=0;
    u64 span=0,skew=0,first=0,last=0;
    for (unsigned r=0;r<regions;r+=step) {
        u64 lo=UINT64_MAX,hi=0,end=0;
        for (unsigned t=0;t<lanes;t++) {
            struct worker *w=&workers[t];
            if (w->start[r]<lo) lo=w->start[r];
            if (w->start[r]>hi) hi=w->start[r];
            if (w->end[r]>end) end=w->end[r];
        }
        if (paired && overlapping(r)) overlaps++;
        if (!r) first=lo;
        last=end;
        span+=end-lo;
        skew+=hi-lo;
    }
    if (!sync_each) span=last-first;
    for (unsigned t=0;t<lanes;t++) {
        struct worker *w=&workers[t];
        cpu+=w->cpu;
        all_cpu+=w->all_cpu;
        minor+=w->minor;
        major+=w->major;
        input+=w->input;
        switches+=w->switches;
        sum+=w->checksum;
    }
    check(sum==expected && !major && !input);
    if (paired) {
        printf("{\"event\":\"pte_scan\",\"layout\":\"%s\",\"replay\":%s,"
               "\"overlapping_reads\":%u,\"mapped\":[",
               layout ? "independent" : "shared",latency ? "true" : "false",overlaps);
        for (unsigned i=0;i<lanes;i++) printf("%s%u",i?",":"",mapped[i]);
        if (config.holes) {
            printf("],\"initial_mapped\":[");
            for (unsigned i=0;i<lanes;i++) printf("%s%u",i?",":"",initial[i]);
            printf("],\"hole_start\":%d,\"hole_pages\":%d,\"window_pages\":%d",
                   PTE_HOLE_START,PTE_HOLES,PTE_WINDOW);
        } else putchar(']');
        printf(",\"role_faults\":[");
        for (unsigned i=0;i<lanes;i++)
            printf("%s%lu",i?",":"",workers[(i+lanes-rotation)%lanes].minor);
        printf("],\"role_cpu\":[");
        for (unsigned i=0;i<lanes;i++)
            printf("%s%lu",i?",":"",workers[(i+lanes-rotation)%lanes].cpu);
        if (config.stagger_ns) {
            /* Use the existing timestamps. No extra clock reads in the measured loop. */
            printf("],\"start_offsets_ns\":[");
            for (unsigned r=0;r<regions;r++) {
                u64 lo=workers[0].start[r];
                for (unsigned i=1;i<lanes;i++)
                    if (workers[i].start[r]<lo) lo=workers[i].start[r];
                for (unsigned t=0;t<lanes;t++)
                    printf("%s%lu",r||t?",":"",workers[(t+lanes-rotation)%lanes].start[r]-lo);
            }
        }
        printf("],\"%s\":[",config.sparse?"sparse_ns":config.holes?"first_hole_ns":"first_load_ns");
        unsigned first=config.sparse ? config.dense : 0;
        if (latency) for (unsigned t=first;t<lanes;t++) for (unsigned r=0;r<regions;r++)
            printf("%s%lu",t==first && !r?"":",",samples[t][r]);
        printf("],");
    } else putchar('{');
    printf("\"elapsed_ns\":%lu,\"full_ns\":%lu,\"skew_ns\":%lu,"
           "\"cpu_ns\":%lu,\"full_cpu_ns\":%lu,\"minor\":%lu,\"major\":%lu,"
           "\"input\":%lu,\"involuntary\":%lu,\"checksum\":%lu,"
           "\"pte_kib\":[%lu,%lu,%lu]}\n",span,last-first,skew,cpu,all_cpu,
           minor,major,input,switches,sum,before,after,reset);
    if (extended && !paired) {
        for (unsigned role=0;role<lanes;role++) {
            struct worker *w=&workers[(role+lanes-rotation)%lanes];
            printf("%lu %lu %lu\n",w->minor,w->cpu,w->switches);
        }
        if (latency) {
            for (unsigned role=0;role<lanes;role++)
                sys(fwrite(samples[role],sizeof(u64),nfaults(role),stdout)==nfaults(role));
            sys(!fflush(stdout));
        }
    }
}

static unsigned argument(const char *text,unsigned max)
{
    char *end;
    unsigned long value=strtoul(text,&end,10);
    check(end!=text && !*end && value<=max);
    return value;
}

static void paired_arguments(int argc,char **argv)
{
    bool holes=argc==11 && !strcmp(argv[10],"--contiguous-holes");
    if (holes) argc--;
    if (argc!=5 && argc!=10 && argc!=12)
        errx(1,"usage: %s --paired FILE REGIONS CPUS [DENSE SPARSE SPARSE_VMA_PAGES ARRIVAL STAGGER_NS [ORDER SEED | --contiguous-holes]]",argv[0]);
    if (argc>=10)
        config=(struct pte_reader_config){argument(argv[5],PTE_MAX_READERS),
            argument(argv[6],PTE_MAX_READERS),argument(argv[7],1),argv[8],argument(argv[9],100000),
            argc==12?argv[10]:NULL,argc==12?argument(argv[11],UINT32_MAX):0,holes};
#ifdef HB_SQLITE
    check(pte_reader_config_valid(config,true));
#else
    check(pte_reader_config_valid(config,false));
#endif
    char *next=argv[4];
    lanes=config.dense+config.sparse;
    for (unsigned i=0;i<lanes;i++) {
        char *end;
        unsigned long cpu=strtoul(next,&end,10);
        check(end!=next && *end==(i+1==lanes ? '\0' : ',') && cpu<CPU_SETSIZE);
        cpus[i]=cpu;
        for (unsigned j=0;j<i;j++) check(cpus[j]!=cpus[i]);
        next=end+1;
    }
    sync_each=strcmp(config.arrival,"free_running")!=0;
    sys(!prctl(PR_SET_THP_DISABLE,1,0,0,0));
}

int main(int argc,char **argv)
{
    if (argc>1 && !strcmp(argv[1],"run"))
        run_catalog_case(argc,argv,2,"do_fault_around","pte_lock_contention",CASE_NAME);
    paired=argc>1 && !strcmp(argv[1],"--paired");
#ifdef HB_SQLITE
    check(paired);
#endif
    if (paired) {
        paired_arguments(argc,argv);
        argv[1]=argv[2];
        argc=4;
    } else {
        if (argc<4) errx(1,"usage: ptl FILE THREADS REGIONS [CAPACITY VMA:START:COUNT ...]");
        lanes=atoi(argv[2]);
    }
    char *end;
    unsigned long count=strtoul(argv[3],&end,10);
    check(!*end && count<=REGIONS);
    regions=count;
    check(lanes && lanes<=LANES && !(lanes&(lanes-1)));
    check(regions>=2 && regions<=REGIONS && sysconf(_SC_PAGESIZE)==PAGE);
    if (config.stagger_ns) pte_start_ranks(config,regions,ranks);
    setvbuf(stdout,NULL,_IOLBF,0);
    role_mode=!strcmp(argv[argc-1],"--roles");
    if (role_mode) { check(lanes==4 && argc==10); argc--; }
    split_solo=!strcmp(argv[argc-1],"--split-solo");
    if (split_solo) argc--;
    extended=argc!=4;
    check(!extended || argc==5+(int)lanes);
    capacity=paired ? TABLE/lanes : extended ? (unsigned)atoi(argv[4]) : 64;
    check(!split_solo || (lanes==1 && capacity==TABLE));
    check(capacity && capacity<=TABLE/lanes && !(capacity&(capacity-1)));
    for (unsigned t=0;t<lanes;t++) {
        struct demand *d=&access_plan[t];
        if (extended)
            check(sscanf(argv[5+t],"%u:%u:%u",&d->vma,&d->start,&d->count)==3);
        else
            *d=(struct demand){capacity,0,capacity};
        if (paired && t>=config.dense) {
            d->count=1;
#ifndef HB_SQLITE
            if (config.sparse_vma_pages) d->vma=config.sparse_vma_pages;
#endif
        }
        check(d->vma && d->vma<=capacity && d->start<d->vma &&
              d->count && d->count<=d->vma-d->start);
    }
    if (!paired) pin(lanes==16?30:14);
    /* Avoid charging the first store into each latency buffer to the scan. */
    if (extended || paired) memset(samples,1,sizeof(samples));
    pagemap=open("/proc/self/pagemap",O_RDONLY);
    sys(pagemap>=0);
    int fd=prepare(argv[1]);
    pthread_t threads[LANES];
    check(!pthread_barrier_init(&begin,NULL,lanes+1));
    check(!pthread_barrier_init(&done,NULL,lanes+1));
    for (unsigned t=0;t<lanes;t++) {
        workers[t].lane=t;
        check(!pthread_create(threads+t,NULL,reader,workers+t));
    }
    if (role_mode || paired) pthread_barrier_wait(&done);
    u64 expected=0;
    for (unsigned t=0;t<lanes;t++) for (unsigned r=0;r<regions;r++) {
        struct demand d=access_plan[t];
        for (unsigned j=0;j<d.count;j++)
            expected+=value((t*regions+r)*capacity+d.start+j);
    }
#ifdef HB_SQLITE
    expected=regions*(config.dense*ROWS*(ROWS+1)/2+config.sparse);
#endif
    u64 initial=pte_kib();
    create_layout(fd,0);
    u64 shared=pte_kib();
    create_layout(fd,1);
    u64 both=pte_kib();
    check(shared>=initial+regions*4 && both>=shared+regions*lanes*4);
#ifdef HB_SQLITE
    /* Initialize each worker's allocator and statements before accounting VmPTE. */
    for (layout=0;layout<2;layout++) {
        for (rotation=0;rotation<4;rotation++) {
            pthread_barrier_wait(&begin);
            pthread_barrier_wait(&done);
        }
        clear(layout);
    }
#endif
    printf("{\"pid\":%d,\"base\":[%lu,%lu],\"regions\":%u,\"order0_pages\":%u,"
           "\"allocated_kib\":[%lu,%lu,%lu]",getpid(),(uintptr_t)base[0],
           (uintptr_t)base[1],regions,lanes*regions*capacity,initial,shared,both);
    if (paired) {
        /* The fixture has no directory entry. A helper can reopen this fd
         * read-only through procfs after PTE table preparation. */
        struct stat st;
        sys(!fstat(fd,&st));
        printf(",\"fixture_fd\":%d,\"inode\":%ju",fd,(uintmax_t)st.st_ino);
    }
    if (config.stagger_ns) {
        printf(",\"start_ranks\":[");
        for (unsigned r=0;r<regions;r++) for (unsigned t=0;t<lanes;t++)
            printf("%s%u",r||t?",":"",ranks[t][r]);
        putchar(']');
    }
    puts("}");
    if (role_mode || paired) {
        putchar('[');
        for (unsigned t=0;t<lanes;t++) printf("%s%u",t?",":"",workers[t].tid);
        puts("]");
    }
    if (paired) {
        while (scanf("%d%u%u",&layout,&rotation,&latency)==3) {
            check((layout==0||layout==1) && rotation<lanes && latency<=1);
            run_once(expected);
        }
    } else while (scanf("%d%d",&layout,&sync_each)==2) {
        check((layout==0||layout==1) && (sync_each==0||sync_each==1));
        if (extended) {
            check(scanf("%u%u%u",&width,&latency,&rotation)==3);
            if (role_mode)
                check(scanf("%u%u",&sparse_width,&first_width)==2 && sparse_width && sparse_width<=capacity &&
                      (!first_width || (width==128 && first_width<width && !(first_width&(first_width-1)))) &&
                      !(sparse_width&(sparse_width-1)));
            check(width && !(width&(width-1)) && width<=capacity &&
                  latency<=1 && rotation<lanes);
        }
        run_once(expected);
    }
    quit=1;
    pthread_barrier_wait(&begin);
    for (unsigned t=0;t<lanes;t++) {
        check(!pthread_join(threads[t],NULL));
        if (!paired) printf("{\"tid\":%u,\"cpu\":%u}\n",workers[t].tid,worker_cpu(t));
    }
#ifdef HB_SQLITE
    close_queries();
#endif
    close(fd);
    close(pagemap);
    return 0;
}
