/* Warm executable, serial fork/execve/wait. Only the separate stopped
 * launches inspect child mappings. The optional helper holds file PTEs. */
#include "hb.h"
#include "order_fingerprint.h"
#include <elf.h>
#include <fcntl.h>
#include <linux/kernel-page-flags.h>
#include <linux/perf_event.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>

enum { COMMANDS=8, WINDOWS=16, WIDTH=16, PAGES=WINDOWS*WIDTH, PAGE=4096,
       LOADABLE_PAGES=PAGES+1, CODE=0x600000, MAX_LAUNCHES=4096 };

typedef struct {
    unsigned char page[PAGES];
    unsigned n;
    uint16_t demand[WINDOWS];
    char path[2*PAGES+1], result[9];
} Command;

static void shuffle(unsigned char *items,unsigned n,uint32_t *seed)
{
    for (unsigned i=n ? n-1 : 0;i;i--) {
        unsigned j=xorshift32(seed)%(i+1);
        unsigned char tmp=items[i];
        items[i]=items[j];
        items[j]=tmp;
    }
}

static void build_commands(Command *cmd,uint32_t state,bool split_startup)
{
    /* A common startup visits one seeded routine in each reference window.
     * Each command adds 0..7 other routines per window, in irregular order. */
    unsigned char common[WINDOWS];
    for (unsigned i=0;i<WINDOWS;i++) common[i]=i*WIDTH+xorshift32(&state)%WIDTH;
    shuffle(common,WINDOWS,&state);
    for (unsigned k=0;k<COMMANDS;k++) {
        Command *c=&cmd[k];
        memcpy(c->page,common,WINDOWS);
        c->n=WINDOWS;
        for (unsigned i=0;i<WINDOWS;i++) c->demand[common[i]/WIDTH]=1u<<(common[i]%WIDTH);
        for (unsigned w=0;w<WINDOWS;w++) {
            unsigned extra=xorshift32(&state)%8;
            while (extra) {
                unsigned bit=xorshift32(&state)%WIDTH;
                if (c->demand[w]&(1u<<bit)) continue;
                c->demand[w]|=1u<<bit;
                c->page[c->n++]=w*WIDTH+bit;
                extra--;
            }
        }
        shuffle(c->page+WINDOWS,c->n-WINDOWS,&state);
        /* Visit only half the shared windows before the command-specific
         * path. Keep the generated page sets and PRNG stream identical. */
        if (split_startup) {
            const unsigned half=WINDOWS/2;
            memmove(c->page+half,c->page+WINDOWS,c->n-WINDOWS);
            memcpy(c->page+c->n-half,common+half,half);
        }
        uint32_t result=1;
        for (unsigned i=0;i<c->n;i++) {
            unsigned p=c->page[i];
            c->path[2*i]='A'+p/16;
            c->path[2*i+1]='A'+p%16;
            result=result*33+p+1;
        }
        for (unsigned i=0;i<8;i++) c->result[i]='A'+((result>>(28-4*i))&15);
    }
}

static uint64_t plan(Command *cmd,unsigned char *ids,unsigned n,uint32_t seed)
{
    uint64_t hash=ORDER_FINGERPRINT_INITIAL;
    for (unsigned i=0;i<n;i++) ids[i]=i%COMMANDS;
    shuffle(ids,n,&seed);
    for (unsigned i=0;i<n;i++) {
        Command *c=&cmd[ids[i]];
        hash=order_fingerprint_add(hash,PAGES+ids[i]);
        for (unsigned j=0;j<c->n;j++) hash=order_fingerprint_add(hash,c->page[j]);
    }
    return hash;
}

static void validate(Count n,Count seed)
{
    require(n>=COMMANDS && n<=MAX_LAUNCHES && n%COMMANDS==0,
            "launches must be a multiple of 8 in 8..4096");
    require(seed>0 && seed<=UINT32_MAX,"seed must be in 1..4294967295");
}

static Count path_order(const Json *record)
{
    Count version=integer(record,"path_order_version");
    require(version==1 || version==2,"unknown executable path order");
    return version;
}

/* Both early revisions wrote the same complete YAML. Recover their ordering
 * from the matching archive. A detached, unversioned full input is ambiguous. */
void pin_repeated_exec_config(Json *config,const Options *opt,const char *raw)
{
    if (json_object_get(config,"path_order_version") ||
        json_object_get(opt->parameters,"path-order-version")) return;
    Json *job=json_object_get(json_object_get(config,"workloads"),"program");
    if (!json_object_get(config,"measurement") || !json_object_get(config,"repetitions") ||
        !json_object_get(config,"observe_calls") || !json_object_get(job,"generator") ||
        !json_object_get(job,"launches") || !json_object_get(job,"seed") ||
        json_object_get(config,"scales")) return;
    g_autofree char *directory=g_path_get_dirname(opt->config_path);
    g_autofree char *archive=g_build_filename(directory,"rows.jsonl",NULL);
    const char *missing="ambiguous unversioned repeated_exec configuration: include its original rows.jsonl "
                        "or specify --path-order-version 1 or 2";
    FILE *stream=fopen(archive,"r");
    require(stream!=NULL,missing);
    g_autofree char *line=NULL;
    size_t capacity=0;
    require(getline(&line,&capacity,stream)>=0,missing);
    g_autoptr(Json) manifest=json_loads(line,JSON_REJECT_DUPLICATES,NULL);
    g_autofree char *digest=sha256(raw,strlen(raw));
    require(manifest && !g_strcmp0(json_string_value(json_object_get(manifest,"event")),"case") &&
            !g_strcmp0(json_string_value(json_object_get(manifest,"id")),"do_fault_around/normal/repeated_exec") &&
            !g_strcmp0(json_string_value(json_object_get(manifest,"measurement")),"repeated_exec") &&
            !g_strcmp0(json_string_value(json_object_get(manifest,"config_sha256")),digest),
            "repeated_exec archive does not match the supplied configuration; specify --path-order-version");
    while (getline(&line,&capacity,stream)>=0) {
        g_autoptr(Json) row=json_loads(line,JSON_REJECT_DUPLICATES,NULL);
        require(row!=NULL,"invalid repeated_exec archive");
        if (g_strcmp0(json_string_value(json_object_get(row,"event")),"exec_image")) continue;
        Count version=json_object_get(row,"path_order_version") ? path_order(row) : 1;
        if (json_object_get(manifest,"path_order_version"))
            require(path_order(manifest)==version,"inconsistent archived executable path order");
        put(config,"path_order_version",json_integer(version));
        fclose(stream);
        return;
    }
    fclose(stream);
    fail("%s",missing);
}

static void resolve(Case *c,Json *host)
{
    Json *job=get(get(c->plan,"workloads"),"program");
    validate(integer(job,"launches"),integer(job,"seed"));
    path_order(c->plan);
    c->page=integer(host,"base_page_bytes");
    resolve_mapping_sharing(c);
    if (!strcmp(string(c->plan,"mapping_sharing"),"shared"))
        put(c->plan,"mapping_helper",json_pack("{s:s,s:s,s:s,s:i}","generator","mmap_workload",
            "mode","hotset --hold-prefix","verification","smaps","loadable_pages",LOADABLE_PAGES));
    require(!strcmp(string(job,"generator"),"repeated_exec"),"wrong executable image");
    const char *reason=NULL;
    if (strcmp(string(host,"architecture"),"x86_64") || integer(host,"base_page_bytes")!=PAGE)
        reason="requires x86-64 Linux with 4 KiB pages";
    else if (integer(host,"warm_cache_capacity_bytes")<2*PAGES*PAGE)
        reason="insufficient executable cache budget";
    put(c->plan,"host",json_incref(host));
    put(c->plan,"resolved",json_pack("{s:i,s:i,s:i,s:i}","commands",COMMANDS,
        "code_pages",PAGES,"window_pages",WIDTH,"launches_per_pass",(int)integer(job,"launches")));
    applicability(c,reason?"unsupported":"ready",reason);
}

/* The entry stub and the routine table occupy a contiguous prefix of the
 * ELF file. Exclude the trailing section table from the persistent mapping. */
static void check_loadable_prefix(const char *bytes,size_t length)
{
    Elf64_Ehdr header;
    memcpy(&header,bytes,sizeof(header));
    require(!memcmp(header.e_ident,ELFMAG,SELFMAG) &&
            header.e_ident[EI_CLASS]==ELFCLASS64 && header.e_ident[EI_DATA]==ELFDATA2LSB &&
            header.e_machine==EM_X86_64 && header.e_phentsize==sizeof(Elf64_Phdr) &&
            header.e_phoff<=length && header.e_phnum<=(length-header.e_phoff)/sizeof(Elf64_Phdr),
            "invalid repeated_exec ELF headers");
    bool entry=false,code=false;
    for (unsigned i=0;i<header.e_phnum;i++) {
        Elf64_Phdr segment;
        memcpy(&segment,bytes+header.e_phoff+i*sizeof(segment),sizeof(segment));
        if (segment.p_type!=PT_LOAD) continue;
        require(segment.p_offset<=LOADABLE_PAGES*PAGE &&
                segment.p_filesz<=LOADABLE_PAGES*PAGE-segment.p_offset,
                "executable segment outside helper prefix");
        entry|=segment.p_offset==0 && segment.p_filesz<=PAGE && (segment.p_flags&PF_X) &&
               header.e_entry>=segment.p_vaddr && header.e_entry-segment.p_vaddr<segment.p_filesz;
        code|=segment.p_offset==PAGE && segment.p_filesz==PAGES*PAGE &&
               segment.p_vaddr==CODE && (segment.p_flags&PF_X);
    }
    require(entry && code,"unexpected executable loadable layout");
}

static Count clock_ns(void)
{
    struct timespec ts;
    require(!clock_gettime(CLOCK_MONOTONIC_RAW,&ts),"read launch clock");
    return (Count)ts.tv_sec*1000000000+ts.tv_nsec;
}

static Count micros(struct timeval t)
{
    return (Count)t.tv_sec*1000000+t.tv_usec;
}

static void resident(int fd,size_t length)
{
    unsigned char bits[PAGES+8];
    void *p=mmap(NULL,length,PROT_NONE,MAP_PRIVATE,fd,0);
    require(p!=MAP_FAILED && !mincore(p,length,bits),"check executable residency");
    require(!munmap(p,length),"release executable residency check");
    for (size_t i=0;i<(length+PAGE-1)/PAGE;i++)
        require(bits[i]&1,"executable lost residency");
}

static pid_t launch(const char *file,Command *c,bool inspect)
{
    char *args[]={"repeated_exec",c->path,c->result,inspect?"observe":NULL,NULL};
    char *env[]={NULL};
    pid_t parent=getpid(),pid=fork();
    if (!pid) {
        if (inspect && (prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent)) _exit(126);
        execve(file,args,env);
        _exit(127);
    }
    require(pid>0,"fork executable");
    return pid;
}

static struct rusage wait_launch(pid_t pid,bool stop)
{
    int status;
    struct rusage usage;
    pid_t rc;
    do rc=wait4(pid,&status,WUNTRACED,&usage); while (rc<0 && errno==EINTR);
    require(rc==pid,"wait for executable");
    if (stop) require(WIFSTOPPED(status) && WSTOPSIG(status)==SIGSTOP,"missing diagnostic stop");
    else require(WIFEXITED(status) && !WEXITSTATUS(status),"execve or executable checksum failed");
    require(!usage.ru_majflt && !usage.ru_inblock,"executable launch incurred storage activity");
    return usage;
}

/* Per-task kprobes exist only between the two diagnostic stops. Some builds
 * inline do_fault_around. Report the filemap callback separately in that case. */
static int observe_calls(pid_t pid,const char **symbol)
{
    Count type;
    if (!try_read_count("/sys/bus/event_source/devices/kprobe/type",&type)) return -1;
    const char *names[]={"do_fault_around","filemap_map_pages"};
    for (size_t i=0;i<G_N_ELEMENTS(names);i++) {
        struct perf_event_attr attr={.size=sizeof(attr),.type=type,.config1=(uintptr_t)names[i],
            .read_format=PERF_FORMAT_TOTAL_TIME_ENABLED|PERF_FORMAT_TOTAL_TIME_RUNNING};
        int fd=syscall(SYS_perf_event_open,&attr,pid,-1,-1,PERF_FLAG_FD_CLOEXEC);
        if (fd>=0) {
            *symbol=names[i];
            return fd;
        }
    }
    return -1;
}

static Json *diagnose(const char *file,Command *cmd,unsigned k,bool observe,Worker *helper)
{
    pid_t pid=launch(file,cmd,true);
    char proc[64];
    snprintf(proc,sizeof(proc),"/proc/%d/pagemap",pid);
    struct rusage before=wait_launch(pid,true);
    int fd=open(proc,O_RDONLY|O_CLOEXEC);
    uint64_t entries[PAGES];
    off_t start=(CODE/PAGE)*8;
    require(fd>=0 && pread(fd,entries,sizeof(entries),start)==sizeof(entries),"read initial code PTEs");
    for (unsigned i=0;i<PAGES;i++) require(!(entries[i]>>63),"pre-existing executable PTE");
    const char *symbol=NULL;
    int counter=observe?observe_calls(pid,&symbol):-1;
    require(!kill(pid,SIGCONT),"resume command");
    struct rusage after=wait_launch(pid,true);
    uint64_t counts[3]={0};
    if (counter>=0) {
        if (read(counter,counts,sizeof(counts))!=sizeof(counts) || !counts[1] || counts[1]!=counts[2])
            symbol=NULL;
        close(counter);
    }
    require(pread(fd,entries,sizeof(entries),start)==sizeof(entries),"read final code PTEs");
    close(fd);
    Json *masks=json_array();
    int flags=open("/proc/kpageflags",O_RDONLY|O_CLOEXEC);
    bool base=flags>=0;
    const uint64_t large=(1ull<<KPF_COMPOUND_HEAD)|(1ull<<KPF_COMPOUND_TAIL)|
                         (1ull<<KPF_HUGE)|(1ull<<KPF_THP);
    for (unsigned w=0;w<WINDOWS;w++) {
        unsigned mask=0;
        for (unsigned j=0;j<WIDTH;j++) {
            uint64_t entry=entries[w*WIDTH+j],pfn=entry&((1ull<<55)-1),bits;
            if (!(entry>>63)) continue;
            require((entry>>61)&1,"expected file-backed executable PTE");
            mask|=1u<<j;
            if (base && (!pfn || pread(flags,&bits,8,pfn*8)!=8 || (bits&large))) base=false;
        }
        add(masks,json_integer(mask));
    }
    if (flags>=0) close(flags);
    Json *during=mapping_helper_snapshot(helper,LOADABLE_PAGES*PAGE);
    require(!kill(pid,SIGCONT),"resume verified child");
    wait_launch(pid,false);
    Json *row=json_pack("{s:i,s:i,s:s,s:i,s:o,s:I,s:b}","command",k,"pid",pid,"path",cmd->path,
                        "initial_ptes",0,"present",masks,"code_minor",(Count)(after.ru_minflt-before.ru_minflt),
                        "order0_verified",base);
    if (symbol) {
        put(row,"probe",json_string(symbol));
        put(row,"calls",json_integer(counts[0]));
    }
    if (during) put(row,"helper_during",during);
    return row;
}

static void run(Case *c)
{
    Json *job=get(get(c->plan,"workloads"),"program");
    unsigned n=integer(job,"launches"),seed=integer(job,"seed");
    bool observe=json_is_true(get(c->plan,"observe_calls"));
    Command cmd[COMMANDS]={0};
    unsigned char ids[MAX_LAUNCHES];
    Count version=path_order(c->plan);
    build_commands(cmd,seed,version==2);
    g_autofree char *file=g_build_filename(c->opt->build,"repeated_exec",NULL);
    int fd=open(file,O_RDONLY|O_CLOEXEC);
    struct stat st;
    require(fd>=0 && !fstat(fd,&st) && st.st_size>=(PAGES+1)*PAGE &&
            st.st_size<=(PAGES+8)*PAGE,"invalid repeated_exec image");
    g_autofree char *bytes=g_malloc(st.st_size);
    require(pread(fd,bytes,st.st_size,0)==st.st_size,"warm executable");
    check_loadable_prefix(bytes,st.st_size);
    Count checksum=0;
    for (unsigned i=0;i<LOADABLE_PAGES;i++) checksum+=(unsigned char)bytes[i*PAGE];
    g_autofree char *digest=sha256(bytes,st.st_size);
    g_clear_pointer(&bytes,g_free);
    emit(c,json_pack("{s:s,s:s,s:i,s:I,s:I,s:b,s:i,s:I,s:i,s:I}","event","exec_image","sha256",digest,
                     "launches",n,"seed",(Count)seed,"inode",(Count)st.st_ino,"observe_calls",observe,
                     "path_order_version",(int)version,"device",(Count)st.st_dev,"loadable_pages",LOADABLE_PAGES,
                     "loadable_checksum",checksum));
    Worker helper=start_mapping_helper_prefix(c,file,LOADABLE_PAGES,checksum);
    /* Each pass contains a balanced set of commands. Construct the plan
     * outside timing and restart the same schedule for each repetition. */
    for (unsigned r=1;r<=c->opt->repetitions;r++) {
        c->timed_ns=0;
        for (unsigned i=0;c->passes ? i<c->passes : c->timed_ns<c->opt->min_timed_ms*1000000LL;i++) {
            uint64_t hash=plan(cmd,ids,n,pass_seed(seed,i));
            resident(fd,st.st_size);
            Json *held=mapping_helper_snapshot(&helper,LOADABLE_PAGES*PAGE);
            struct rusage a,b;
            require(!getrusage(RUSAGE_SELF,&a),"read launcher usage");
            Count minor=0,system=0,user=0;
            Count t=clock_ns();
            for (unsigned j=0;j<n;j++) {
                require(!interrupted,"interrupted executable measurement");
                struct rusage u=wait_launch(launch(file,&cmd[ids[j]],false),false);
                minor+=u.ru_minflt;
                system+=micros(u.ru_stime);
                user+=micros(u.ru_utime);
            }
            Count elapsed=clock_ns()-t;
            require(!getrusage(RUSAGE_SELF,&b),"read launcher usage");
            resident(fd,st.st_size);
            c->timed_ns+=elapsed;
            Json *batch=json_pack("{s:s,s:i,s:i,s:i,s:o,s:I,s:I,s:I,s:I,s:I,s:i,s:i,s:b}",
                "event","exec_batch","repetition",r,"pass",i+1,"verified",n,
                "fingerprint",json_sprintf("%016" PRIx64,hash),"elapsed_ns",elapsed,"minor",minor,
                "child_system_us",system,"child_user_us",user,"parent_system_us",micros(b.ru_stime)-micros(a.ru_stime),
                "major",0,"block_input",0,"resident",true);
            if (held) {
                put(batch,"helper_before",held);
                put(batch,"helper_after",mapping_helper_snapshot(&helper,LOADABLE_PAGES*PAGE));
            }
            emit(c,batch);
        }
    }
    for (unsigned r=1;r<=c->opt->repetitions;r++) {
        resident(fd,st.st_size);
        Json *held=mapping_helper_snapshot(&helper,LOADABLE_PAGES*PAGE);
        Json *rows=json_array();
        for (unsigned k=0;k<COMMANDS;k++) add(rows,diagnose(file,&cmd[k],k,observe,&helper));
        resident(fd,st.st_size);
        Json *profile=json_pack("{s:s,s:i,s:o}","event","exec_profile","repetition",r,"commands",rows);
        if (held) {
            put(profile,"helper_before",held);
            put(profile,"helper_after",mapping_helper_snapshot(&helper,LOADABLE_PAGES*PAGE));
        }
        emit(c,profile);
    }
    if (helper.pid) stop_worker(&helper);
    struct stat end;
    require(!stat(file,&end) && end.st_dev==st.st_dev && end.st_ino==st.st_ino &&
            end.st_size==st.st_size && end.st_mtim.tv_sec==st.st_mtim.tv_sec &&
            end.st_mtim.tv_nsec==st.st_mtim.tv_nsec,"executable changed during measurement");
    close(fd);
}

static void profile(Json *trial,Json *commands,const Command *cmd,bool observe)
{
    require(json_array_size(commands)==COMMANDS,"incomplete execution profile");
    Count demanded=0,installed=0,faults=0,verified=0;
    const char *source=NULL;
    Count calls=0,probed=0;
    bool seen=false;
    for (unsigned k=0;k<COMMANDS;k++) {
        Json *row=json_array_get(commands,k),*masks=get(row,"present");
        require(integer(row,"command")==k && integer(row,"pid")>0 &&
                !strcmp(string(row,"path"),cmd[k].path) && integer(row,"initial_ptes")==0 &&
                json_array_size(masks)==WINDOWS,"inconsistent command profile");
        Count n=0;
        for (unsigned w=0;w<WINDOWS;w++) {
            Json *v=json_array_get(masks,w);
            Count mask=json_integer_value(v);
            require(json_is_integer(v) && mask>=0 && mask<=UINT16_MAX &&
                    (mask&cmd[k].demand[w])==cmd[k].demand[w],"missing demanded code page");
            n+=__builtin_popcount(mask);
        }
        Count minor=integer(row,"code_minor");
        require(minor>0 && minor<=G_MAXINT && json_is_boolean(get(row,"order0_verified")),
                "invalid executable fault evidence");
        if (json_is_true(get(row,"order0_verified"))) {
            verified++;
            if (n>minor) seen=true;
        }
        if (json_object_get(row,"probe") || json_object_get(row,"calls")) {
            const char *name=string(row,"probe");
            Count count=integer(row,"calls");
            require(observe && (!strcmp(name,"do_fault_around") || !strcmp(name,"filemap_map_pages")) &&
                    count>=0 && count<=G_MAXINT,"invalid executable probe");
            if (!source) source=name;
            if (!strcmp(name,source)) {
                probed++;
                calls+=count;
            }
        }
        demanded+=cmd[k].n;
        installed+=n;
        faults+=minor;
    }
    put(trial,"order0_verified_commands",json_integer(verified));
    put(trial,"demanded_pages_per_window",json_real((double)demanded/(COMMANDS*WINDOWS)));
    put(trial,"demanded_code_pages_per_launch",json_real((double)demanded/COMMANDS));
    put(trial,"new_code_ptes_per_launch",json_real((double)installed/COMMANDS));
    put(trial,"unused_code_ptes_per_launch",json_real((double)(installed-demanded)/COMMANDS));
    put(trial,"code_minor_faults_per_launch",json_real((double)faults/COMMANDS));
    bool direct=probed==COMMANDS && calls>0;
    if (observe) {
        put(trial,"probe",probed==COMMANDS?json_string(source):json_null());
        put(trial,"calls_per_launch",probed==COMMANDS?json_real((double)calls/COMMANDS):json_null());
    }
    put(trial,"heuristic_exercised",direct||seen?json_true():json_null());
    put(trial,"exercise_evidence",json_string(direct?source:seen?"neighboring_code_installations":
        verified==COMMANDS?"no_neighbor_install_witness":"order_0_unverified"));
    record_normal_qualification(trial,(Qualification){direct||seen?1:-1,1});
}

static void accumulate(Count *sum,Count value)
{
    require(value>=0 && value<=G_MAXINT64-*sum,"invalid executable batch total");
    *sum+=value;
}

static Json *summary(const Json *events,Count repetitions)
{
    Json *images=get(events,"exec_image"),*batches=get(events,"exec_batch"),*profiles=get(events,"exec_profile");
    Count passes=json_integer_value(json_object_get(events,"passes"));
    Count target=json_integer_value(json_object_get(events,"min_timed_ms"))*1000000;
    require(repetitions>0 && ((target>0)!=(passes>0)) && json_array_size(images)==1 &&
            json_array_size(profiles)==(size_t)repetitions,"invalid executable measurement plan");
    Json *image=json_array_get(images,0);
    if (json_object_get(events,"mapping_sharing"))
        require(integer(image,"loadable_pages")==LOADABLE_PAGES &&
                integer(image,"loadable_checksum")>=0 && integer(image,"loadable_checksum")<=LOADABLE_PAGES*255,
                "invalid executable loadable prefix");
    require(json_is_boolean(get(image,"observe_calls")),"missing executable probe setting");
    const char *digest=string(image,"sha256");
    require(strlen(digest)==64 && strspn(digest,"0123456789abcdef")==64,"invalid executable digest");
    validate(integer(image,"launches"),integer(image,"seed"));
    unsigned n=integer(image,"launches"),seed=integer(image,"seed");
    Command cmd[COMMANDS]={0};
    unsigned char ids[MAX_LAUNCHES];
    /* Archives predating the split startup have no path-order marker. */
    Count version=json_object_get(image,"path_order_version") ? path_order(image) : 1;
    if (json_object_get(events,"path_order_version"))
        require(json_object_get(image,"path_order_version") && path_order(events)==version,
                "executable path order differs from case manifest");
    build_commands(cmd,seed,version==2);
    Json *rows=json_array();
    size_t pos=0;
    for (Count r=1;r<=repetitions;r++) {
        Count i=0,elapsed=0,minor=0,system=0,child=0,user=0;
        while (passes ? i<passes : elapsed<target) {
            Json *batch=json_array_get(batches,pos++);
            char fingerprint[17];
            snprintf(fingerprint,sizeof(fingerprint),"%016" PRIx64,plan(cmd,ids,n,pass_seed(seed,i)));
            require(batch && integer(batch,"repetition")==r && integer(batch,"pass")==i+1 &&
                    integer(batch,"verified")==n && json_is_true(get(batch,"resident")) &&
                    !integer(batch,"major") && !integer(batch,"block_input") &&
                    !strcmp(string(batch,"fingerprint"),fingerprint) && integer(batch,"elapsed_ns")>0 &&
                    integer(batch,"minor")>0,"invalid or missing executable batch");
            accumulate(&elapsed,integer(batch,"elapsed_ns"));
            accumulate(&minor,integer(batch,"minor"));
            accumulate(&system,integer(batch,"parent_system_us"));
            accumulate(&child,integer(batch,"child_system_us"));
            accumulate(&user,integer(batch,"child_user_us"));
            i++;
        }
        Count total=i*n;
        Json *row=json_pack("{s:I,s:I,s:I,s:I,s:f,s:f,s:f,s:f,s:f}",
            "repetition",r,"passes",i,"launches",total,"elapsed_ns",elapsed,
            "elapsed_us_per_launch",elapsed/1000.0/total,"system_us_per_launch",((double)system+child)/total,
            "child_system_us_per_launch",(double)child/total,"child_user_us_per_launch",(double)user/total,
            "minor_faults_per_launch",(double)minor/total);
        Json *replay=json_array_get(profiles,r-1);
        require(integer(replay,"repetition")==r,"wrong execution profile repetition");
        profile(row,get(replay,"commands"),cmd,json_is_true(get(image,"observe_calls")));
        add(rows,row);
    }
    require(pos==json_array_size(batches),"unexpected executable batches");
    const char *metrics[]={"elapsed_us_per_launch","system_us_per_launch","child_system_us_per_launch",
        "child_user_us_per_launch","minor_faults_per_launch","demanded_pages_per_window",
        "demanded_code_pages_per_launch","new_code_ptes_per_launch","unused_code_ptes_per_launch",
        "code_minor_faults_per_launch"};
    Json *report=json_pack("{s:o,s:o,s:s,s:s}","individual",rows,
        "statistics",repetition_statistics(rows,metrics,G_N_ELEMENTS(metrics)),
        "primary_metric",metrics[0],"image_sha256",digest);
    if (json_object_get(events,"path_order_version"))
        put(report,"path_order_version",json_integer(version));
    summarize_qualification(report,rows);
    return report;
}

static void print_results(const char *name,const Json *report)
{
    printf("%s   elapsed microseconds per launch   code metrics from separate replay\n",name);
    print_metric_statistics(get(report,"statistics"));
}

static const Measurement repeated_exec={
    .name="repeated_exec",.repeatable=true,.diskless=true,
    .resolve=resolve,.run=run,.summarize=summary,.print=print_results,
    .events=(const char *const[]){"exec_image","exec_batch","exec_profile","mapping_helper",NULL},
    .parameters=(const Parameter[]){{"observe-calls","observe_calls"},{"path-order-version","path_order_version"},
                                    {"mapping-sharing","mapping_sharing"},
                                    {"launches","workloads.program.launches"},
                                    {"seed","workloads.program.seed"},{NULL,NULL}},
};
REGISTER_MEASUREMENT(repeated_exec);
