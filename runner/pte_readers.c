#include "hb.h"
#include "../workloads/generators/pte_reader_config.h"
#include <sched.h>

#define TABLE_BYTES (2LL*1024*1024)
#define SQL_READER "sqlite_pte_shards"
static const char *const layouts[]={"shared","independent"};

static const char *generator(Case *c)
{
    return string(get(get(c->plan,"workloads"),"readers"),"generator");
}

static struct pte_reader_config reader_config(Json *obj,bool sql)
{
    /* Earlier archives imply the original four synchronized readers. */
    if (!obj) return (struct pte_reader_config){.dense=3,.sparse=1,.arrival="synchronized"};
    Count dense=integer(obj,"dense"), sparse=integer(obj,"sparse");
    Count vma=integer(obj,"sparse_vma_pages"), stagger=integer(obj,"stagger_ns");
    require(dense>=1 && dense<=PTE_MAX_READERS && sparse>=0 && sparse<=PTE_MAX_READERS &&
            vma>=0 && vma<=1 && stagger>=0 && stagger<=100000,
            "invalid reader counts, sparse VMA size or stagger delay");
    const char *order=json_object_get(obj,"stagger_order") ? string(obj,"stagger_order") : NULL;
    Count seed=json_object_get(obj,"stagger_seed") ? integer(obj,"stagger_seed") : 0;
    require(seed>=0 && seed<=UINT32_MAX,"stagger seed outside 32-bit range");
    bool holes=json_object_get(obj,"pte_layout")!=NULL;
    require(!holes || !strcmp(string(obj,"pte_layout"),"contiguous_holes"),"unknown reader PTE layout");
    struct pte_reader_config cfg={dense,sparse,vma,string(obj,"arrival"),stagger,order,seed,holes};
    require(pte_reader_config_valid(cfg,sql),
            "invalid reader mix, VMA or arrival settings. Staggered starts use balanced with a "
            "nonzero seed, or dense_first or sparse_first without a seed");
    return cfg;
}

/* preferred_cpus lists physical cores before SMT siblings. Reject unknown topology. */
static Json *physical_cpus(Json *host,unsigned readers)
{
    Json *preferred=get(host,"preferred_cpus"), *cores=json_array();
    g_autoptr(GHashTable) seen=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,NULL);
    size_t i;
    Json *v;
    json_array_foreach(preferred,i,v) {
        int cpu=json_integer_value(v);
        if (cpu<0 || cpu>=CPU_SETSIZE) continue;
        g_autofree char *path=g_strdup_printf("/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",cpu);
        g_autofree char *siblings=read_optional(path);
        if (siblings && g_hash_table_add(seen,g_strdup(siblings))) add(cores,json_integer(cpu));
    }
    Json *selected=json_array();
    for (size_t j=0;j<readers && j<json_array_size(cores);j++)
        add(selected,json_incref(json_array_get(cores,json_array_size(cores)>=2*readers ? 2*j+1 : j)));
    json_decref(cores);
    return selected;
}

static void resolve(Case *c,Json *host)
{
    resolve_mapping_sharing(c);
    bool sql=!strcmp(generator(c),SQL_READER);
    require(!sql && !strcmp(generator(c),"pte_readers"),"expected the C reader");
    require(!sql || strcmp(string(c->plan,"mapping_sharing"),"shared"),
            "mapping sharing requires the C reader");
    require(sql || !strcmp(generator(c),"pte_readers"),"invalid mixed reader generator");
    require(sql==g_str_has_prefix(string(c->plan,"name"),"sqlite_"),"mixed reader case mismatch");
    Json *settings=get(c->plan,"readers");
    if (!strcmp(string(settings,"arrival"),"staggered")) {
        if (!json_object_get(settings,"stagger_order")) put(settings,"stagger_order",json_string("balanced"));
        if (!strcmp(string(settings,"stagger_order"),"balanced") && !json_object_get(settings,"stagger_seed"))
            put(settings,"stagger_seed",json_integer(42));
    }
    struct pte_reader_config cfg=reader_config(settings,sql);
    require(cfg.holes==!strcmp(string(c->plan,"name"),"contended_pte_holes"),
            "contended_pte_holes requires four synchronized dense readers and contiguous holes");
    unsigned readers=cfg.dense+cfg.sparse;
    Json *budget=get(get(c->plan,"resources"),"memory_budget");
    Count min=capacity(string(budget,"min")), max=capacity(string(budget,"max"));
    require(min>=2*TABLE_BYTES && max>=min && max<=128*TABLE_BYTES &&
            !(min%TABLE_BYTES) && !(max%TABLE_BYTES),"mixed files need even MiB limits in 4..256 MiB");
    Count passes=integer(c->plan,"latency_passes");
    require(passes>=1 && passes<=128,"latency passes must be in 1..128");
    Count bytes=MIN(max,fraction(integer(host,"effective_ram_bytes"),budget,"fraction_of_ram",TABLE_BYTES));
    Json *cpus=physical_cpus(host,readers);
    g_autofree char *config_path=g_strdup_printf("/boot/config-%s",string(host,"kernel"));
    g_autofree char *config=read_optional(config_path);
    bool split=config && strstr(config,"CONFIG_SPLIT_PTE_PTLOCKS=y");
    const char *reason=NULL;
    if (strcmp(string(host,"architecture"),"x86_64") || integer(host,"base_page_bytes")!=4096)
        reason="requires x86-64 with 4 KiB pages";
    else if (!split) reason="cannot confirm split PTE locks in the running kernel's /boot/config";
    else if (json_array_size(cpus)!=readers) reason="one distinct physical core required per reader";
    else if (geteuid() || access("/proc/kpageflags",R_OK)) reason="order-0 verification requires privileged pagemap access";
    else if (bytes<min || integer(host,"warm_cache_capacity_bytes")<bytes*2)
        reason="insufficient warm cache capacity or memory budget";
    else if (integer(get(host,"scratch"),"free_bytes")<bytes+TABLE_BYTES)
        reason="insufficient scratch filesystem space";
    put(c->plan,"host",json_incref(host));
    put(c->plan,"resolved",json_pack("{s:o,s:I,s:I,s:b,s:i,s:i,s:i}",
        "cpus",cpus,"regions",bytes/TABLE_BYTES,"file_bytes",bytes,"split_pte_locks",split,
        "pages_per_mapping",PTE_TABLE_PAGES/readers,"dense_readers",cfg.dense,"sparse_readers",cfg.sparse));
    applicability(c,reason?"unsupported":"ready",reason);
}

static Json *reply(Worker *w)
{
    g_autofree char *line=worker_line(w,"mixed reader initialization",240);
    Json *answer=json_loads(line,JSON_REJECT_DUPLICATES,NULL);
    require(answer!=NULL,"invalid mixed reader response");
    return answer;
}

static void run(Case *c)
{
    Json *config=get(c->plan,"resolved"), *cpus=get(config,"cpus");
    Json *settings=get(c->plan,"readers");
    struct pte_reader_config cfg=reader_config(settings,!strcmp(generator(c),SQL_READER));
    unsigned readers=cfg.dense+cfg.sparse;
    Count n=integer(config,"regions"), passes=integer(c->plan,"latency_passes");
    g_autoptr(GString) mask=g_string_new(NULL);
    for (unsigned i=0;i<readers;i++)
        g_string_append_printf(mask,"%s%d",i?",":"",(int)json_integer_value(json_array_get(cpus,i)));
    g_autofree char *exe=g_build_filename(c->opt->build,generator(c),NULL);
    g_autofree char *path=g_build_filename(c->work,"shards",NULL);
    g_autofree char *regions=g_strdup_printf("%d",(int)n);
    g_autofree char *dense=g_strdup_printf("%u",cfg.dense);
    g_autofree char *sparse=g_strdup_printf("%u",cfg.sparse);
    g_autofree char *vma=g_strdup_printf("%u",cfg.sparse_vma_pages);
    g_autofree char *stagger_ns=g_strdup_printf("%" G_GUINT64_FORMAT,(guint64)cfg.stagger_ns);
    g_autofree char *seed=g_strdup_printf("%u",cfg.stagger_seed);
    char *args[]={exe,"--paired",path,regions,mask->str,dense,sparse,vma,(char *)cfg.arrival,
                  stagger_ns,(char *)cfg.stagger_order,seed,NULL};
    if (cfg.holes) {
        args[10]="--contiguous-holes";
        args[11]=NULL;
    }
    Worker w=spawn_worker(args);
    g_autoptr(Json) info=reply(&w);
    put(info,"tids",reply(&w));
    put(info,"cpus",json_incref(cpus));
    put(info,"generator",json_string(generator(c)));
    put(info,"readers",json_incref(settings));
    put(info,"latency_passes",json_integer(passes));
    require(integer(info,"pid")==w.pid && integer(info,"regions")==n,"wrong mixed worker");
    Worker helper={0};
    if (!strcmp(string(c->plan,"mapping_sharing"),"shared")) {
        g_autofree char *fixture=g_strdup_printf("/proc/%d/fd/%" JSON_INTEGER_FORMAT,
                                               w.pid,integer(info,"fixture_fd"));
        helper=start_mapping_helper(c,fixture,n*PTE_TABLE_PAGES);
    }
    put(info,"event",json_string("pte_readers"));
    emit(c,json_incref(info));
    for (int layout=0;layout<2;layout++) {
        send_command(&w,"%d 0 0",layout);
        json_decref(event(&w,"pte_scan",60));
    }
    for (unsigned i=0;i<c->opt->repetitions;i++) {
        unsigned rotation=i%readers;
        Json *trial=json_pack("{s:s,s:i,s:i,s:o}","event","pte_pair","repetition",i+1,
                              "rotation",rotation,"before",mapping_reclaim_snapshot());
        Json *scans=json_array();
        Count target=c->opt->min_timed_ms*1000000LL;
        Count elapsed[2]={0,0}, timed=0;
        for (Count pass=0; pass<timed+passes || !timed; pass++) {
            bool replay=c->passes ? timed==c->passes : timed && elapsed[0]>=target && elapsed[1]>=target;
            for (int arm=0;arm<2;arm++) {
                int layout=(i+arm+pass)%2;
                g_autoptr(Json) held=mapping_helper_snapshot(&helper,n*TABLE_BYTES);
                send_command(&w,"%d %u %d",layout,rotation,replay);
                Json *scan=event(&w,"pte_scan",60);
                if (held) {
                    put(scan,"helper_before",g_steal_pointer(&held));
                    put(scan,"helper_after",mapping_helper_snapshot(&helper,n*TABLE_BYTES));
                }
                if (!replay) {
                    Count ns=integer(scan,"elapsed_ns");
                    require(ns>0 && ns<=G_MAXINT64-elapsed[layout],"invalid timing duration");
                    elapsed[layout]+=ns;
                }
                add(scans,scan);
            }
            if (!replay) timed++;
        }
        if (target || c->passes>1) put(trial,"timing_passes",json_integer(timed));
        put(trial,"scans",scans);
        put(trial,"after",mapping_reclaim_snapshot());
        emit(c,trial);
    }
    finish_worker(&w);
    if (helper.pid) stop_worker(&helper);
}

static Count count_at(Json *a,unsigned i)
{
    Json *v=json_array_get(a,i);
    require(json_is_integer(v) && json_integer_value(v)>=0,"invalid mixed reader counter");
    return json_integer_value(v);
}

static int compare(const void *a,const void *b)
{
    Count x=*(const Count *)a,y=*(const Count *)b;
    return (x>y)-(x<y);
}

static Count expected_checksum(Count n,bool sql,struct pte_reader_config cfg)
{
    if (sql) return n*(cfg.dense*126*127/2+cfg.sparse);
    Count sum=0;
    Count pages=PTE_TABLE_PAGES/(cfg.dense+cfg.sparse);
    Count dense_pages=cfg.dense*pages*n;
    for (Count i=0;i<dense_pages;i++) sum+=1+i%251;
    for (Count i=0;i<cfg.sparse*n;i++) sum+=1+(dense_pages+i*pages)%251;
    return sum;
}

static const char *latency_key(struct pte_reader_config cfg)
{
    return cfg.sparse?"sparse_ns":cfg.holes?"first_hole_ns":"first_load_ns";
}

static void validate_scan(Json *s,Count n,bool sql,Count checksum,bool latency,
                          struct pte_reader_config cfg)
{
    unsigned readers=cfg.dense+cfg.sparse, pages=PTE_TABLE_PAGES/readers;
    Json *samples=get(s,latency_key(cfg));
    Json *pte=get(s,"pte_kib"), *mapped=get(s,"mapped"), *faults=get(s,"role_faults"), *cpu=get(s,"role_cpu");
    require(!strcmp(string(s,"event"),"pte_scan") && get(s,"replay")==json_boolean(latency) &&
            integer(s,"elapsed_ns")>0 && integer(s,"full_ns")>=integer(s,"elapsed_ns") &&
            (strcmp(cfg.arrival,"free_running") || integer(s,"full_ns")==integer(s,"elapsed_ns")) &&
            integer(s,"cpu_ns")>0 && integer(s,"full_cpu_ns")>=integer(s,"cpu_ns") &&
            integer(s,"overlapping_reads")>=0 && integer(s,"overlapping_reads")<=n &&
            integer(s,"checksum")==checksum && !integer(s,"major") && !integer(s,"input") &&
            json_array_size(pte)==3 && count_at(pte,0)>=n*(1+readers)*4 && count_at(pte,0)==count_at(pte,1) &&
            count_at(pte,1)==count_at(pte,2),"invalid PTE timing, checksum, tables or storage activity");
    require(json_array_size(mapped)==readers && json_array_size(faults)==readers && json_array_size(cpu)==readers &&
            json_is_array(samples) && json_array_size(samples)==(size_t)(latency?n*(cfg.sparse?cfg.sparse:readers):0),
            "incomplete mixed reader samples");
    Json *initial=json_object_get(s,"initial_mapped");
    require(cfg.holes==!!initial && cfg.holes==!!json_object_get(s,"first_hole_ns"),
            "unexpected or missing initial PTE evidence");
    if (cfg.holes)
        require(json_array_size(initial)==readers && integer(s,"hole_start")==PTE_HOLE_START &&
                integer(s,"hole_pages")==PTE_HOLES && integer(s,"window_pages")==PTE_WINDOW &&
                !json_object_get(s,"first_load_ns"),"invalid PTE hole geometry");
    Count total=0,work=0;
    for (unsigned j=0;j<readers;j++) {
        bool sparse=j>=cfg.dense;
        Count minimum=sparse ? (sql?2:1) : (sql?127:pages);
        Count maximum=sparse && cfg.sparse_vma_pages ? (sql?3:1) : pages;
        if (cfg.holes)
            require(count_at(initial,j)==n*pages/PTE_WINDOW*(PTE_WINDOW-PTE_HOLES),
                    "incorrect initial PTE population");
        require(count_at(mapped,j)>=minimum*n && count_at(mapped,j)<=maximum*n && count_at(faults,j)>=n &&
                count_at(faults,j)<=INT_MAX && count_at(cpu,j)>0 && count_at(cpu,j)<=G_MAXINT64/readers,
                "missing demand mappings or reader faults");
        total+=count_at(faults,j);
        work+=count_at(cpu,j);
    }
    require(integer(s,"minor")==total && integer(s,"cpu_ns")==work,"reader totals disagree");
    if (cfg.stagger_order) {
        Json *offsets=get(s,"start_offsets_ns");
        require(json_array_size(offsets)==(size_t)n*readers,"missing reader start offsets");
        Count skew=0;
        for (Count r=0;r<n;r++) {
            Count lo=G_MAXINT64, hi=0;
            for (unsigned t=0;t<readers;t++) {
                Count offset=count_at(offsets,r*readers+t);
                lo=MIN(lo,offset);
                hi=MAX(hi,offset);
            }
            require(lo==0 && hi<=G_MAXINT64-skew,"invalid reader start offsets");
            skew+=hi;
        }
        require(skew==integer(s,"skew_ns"),"reader starts disagree with skew");
    }
}

/* A timing pass always includes both layouts. Keep counts and times additive
 * so the rate denominator is the sum of measured spans, excluding setup. */
static void accumulate_timing(Json *sum,Json *scan)
{
    const char *fields[]={"elapsed_ns","full_ns","cpu_ns","full_cpu_ns","minor",
                          "overlapping_reads","skew_ns","involuntary","checksum"};
    for (size_t i=0;i<G_N_ELEMENTS(fields);i++) {
        const char *key=fields[i];
        if (!json_object_get(sum,key) && !json_object_get(scan,key)) continue;
        Count a=integer(sum,key), b=integer(scan,key);
        require(a>=0 && b>=0 && b<=G_MAXINT64-a,"invalid accumulated timing");
        put(sum,key,json_integer(a+b));
    }
    const char *vectors[]={"mapped","role_faults","role_cpu","initial_mapped"};
    for (size_t i=0;i<G_N_ELEMENTS(vectors);i++) {
        if (!json_object_get(sum,vectors[i]) && !json_object_get(scan,vectors[i])) continue;
        Json *dst=get(sum,vectors[i]), *src=get(scan,vectors[i]);
        for (size_t j=0;j<json_array_size(dst);j++) {
            Count a=count_at(dst,j),b=count_at(src,j);
            require(b<=G_MAXINT64-a,"invalid accumulated role counter");
            json_array_set_new(dst,j,json_integer(a+b));
        }
    }
    if (json_object_get(sum,"start_offsets_ns"))
        require(!json_array_extend(get(sum,"start_offsets_ns"),get(scan,"start_offsets_ns")),"start offsets");
}

static Json *summarize_pairs(const Json *events,Count repetitions)
{
    Json *starts=get(events,"pte_readers"), *pairs=get(events,"pte_pair"), *p;
    require(json_array_size(starts)==1 && repetitions>0 && (Count)json_array_size(pairs)==repetitions,
            "incomplete mixed reader pairs");
    Json *info=json_array_get(starts,0);
    Count n=integer(info,"regions"), passes=integer(info,"latency_passes");
    bool sql=!strcmp(string(info,"generator"),SQL_READER);
    struct pte_reader_config cfg=reader_config(json_object_get(info,"readers"),sql);
    require(cfg.holes==json_is_true(json_object_get(events,"contended_pte_holes")),
            "PTE preparation differs from archived testcase");
    unsigned readers=cfg.dense+cfg.sparse;
    Count pages=PTE_TABLE_PAGES/readers;
    const char *sample_key=latency_key(cfg);
    const char *ratio_key=cfg.holes?"first_hole_p99_ratio":
                          cfg.sparse?"sparse_p99_ratio":(sql?"aggregate_p99_ratio":"first_load_p99_ratio");
    const char *sample_unit=cfg.holes?"first missing page":sql?(cfg.sparse?"lookup":"aggregate"):(cfg.sparse?"load":"first load");
    Count touches=cfg.dense*(sql?126:pages)+cfg.sparse;
    Json *mem=get(info,"allocated_kib"), *base=get(info,"base");
    require((sql || !strcmp(string(info,"generator"),"pte_readers")) &&
            n>=2 && n<=PTE_MAX_REGIONS && passes>=1 && passes<=128 && integer(info,"order0_pages")==512*n &&
            integer(info,"pid")>0 && json_array_size(get(info,"tids"))==readers &&
            json_array_size(get(info,"cpus"))==readers && json_array_size(base)==2 &&
            count_at(base,0)>0 && count_at(base,1)>0 &&
            !(count_at(base,0)%TABLE_BYTES) && !(count_at(base,1)%TABLE_BYTES) &&
            llabs(count_at(base,0)-count_at(base,1))>=readers*n*TABLE_BYTES &&
            json_array_size(mem)==3 && count_at(mem,1)-count_at(mem,0)>=4*n &&
            count_at(mem,2)-count_at(mem,1)>=4*readers*n,"invalid mixed reader geometry");
    Count sample_count=n*(cfg.sparse?cfg.sparse:readers);
    if (cfg.stagger_order) {
        uint8_t ranks[PTE_MAX_READERS][PTE_MAX_REGIONS];
        pte_start_ranks(cfg,n,ranks);
        Json *plan=get(info,"start_ranks");
        require(json_array_size(plan)==(size_t)n*readers,"missing stagger schedule");
        for (Count r=0;r<n;r++) for (unsigned t=0;t<readers;t++)
            require(count_at(plan,r*readers+t)==ranks[t][r],"unexpected stagger schedule");
    }
    for (unsigned i=0;i<readers;i++) {
        require(count_at(get(info,"tids"),i)>0 && count_at(get(info,"cpus"),i)<CPU_SETSIZE,
                "invalid reader identity");
        for (unsigned j=0;j<i;j++)
            require(count_at(get(info,"tids"),i)!=count_at(get(info,"tids"),j) &&
                    count_at(get(info,"cpus"),i)!=count_at(get(info,"cpus"),j),"duplicate worker");
    }
    Count checksum=expected_checksum(n,sql,cfg);
    Count fixed=json_integer_value(json_object_get(events,"passes"));
    Count target=json_integer_value(json_object_get(events,"min_timed_ms"))*1000000LL;
    Json *trials=json_array();
    size_t i;
    json_array_foreach(pairs,i,p) {
        Json *scans=get(p,"scans");
        Count timed=(target || fixed>1) ? integer(p,"timing_passes") : 1;
        require(timed>0 && timed<=G_MAXINT && (!fixed || timed==fixed) &&
                (target || fixed>1 || !json_object_get(p,"timing_passes")),
                "invalid timing pass count");
        require(integer(p,"repetition")==1+(Count)i && integer(p,"rotation")==((Count)i)%readers &&
                (Count)json_array_size(scans)==2*(timed+passes),"invalid mixed reader execution order");
        Json *before=get(p,"before");
        require(json_equal(before,get(p,"after")) && integer(before,"pgscan_file")>=0 &&
                integer(before,"pgscan_anon")>=0 && integer(before,"pgsteal_file")>=0 &&
                integer(before,"pgsteal_anon")>=0,"host reclaim during mixed reader pair");
        Json *trial=json_pack("{s:I,s:I,s:I}","repetition",(Count)i+1,"regions",n,
                              "samples_per_layout",passes*sample_count);
        Count prior[2]={0,0};
        if (target || fixed>1) put(trial,"timing_passes",json_integer(timed));
        for (int a=0;a<2;a++) {
            g_autoptr(GArray) samples=g_array_new(FALSE,FALSE,sizeof(Count));
            Json *result=NULL;
            for (Count k=0;k<timed+passes;k++) {
                Json *s=json_array_get(scans,2*k+((i+a+k)%2));
                require(!strcmp(string(s,"layout"),layouts[a]),"incorrect PTE layout order");
                validate_scan(s,n,sql,checksum,k>=timed,cfg);
                if (k<timed) {
                    if (k) {
                        prior[a]=integer(result,"elapsed_ns");
                        accumulate_timing(result,s);
                    } else result=json_deep_copy(s);
                    continue;
                }
                for (Count j=0;j<sample_count;j++) {
                    Count ns=count_at(get(s,sample_key),j);
                    require(ns>0,"invalid reader latency");
                    g_array_append_val(samples,ns);
                }
            }
            g_array_sort(samples,compare);
            require(result && integer(result,"elapsed_ns")>=target,"incomplete layout duration");
            if (cfg.holes) {
                Count newly_present=0;
                for (unsigned t=0;t<readers;t++)
                    newly_present+=count_at(get(result,"mapped"),t)-count_at(get(result,"initial_mapped"),t);
                put(result,"new_ptes",json_integer(newly_present));
                put(result,"minor_per_region",json_real((double)integer(result,"minor")/(n*timed)));
                put(result,"new_ptes_per_region",json_real((double)newly_present/(n*timed)));
            }
            put(result,"work_per_second",json_real(touches*n*timed*1e9/integer(result,"elapsed_ns")));
            put(result,"full_work_per_second",json_real(touches*n*timed*1e9/integer(result,"full_ns")));
            put(result,"cpu_ms",json_real(integer(result,"cpu_ns")/1e6));
            put(result,"full_cpu_ms",json_real(integer(result,"full_cpu_ns")/1e6));
            put(result,"p95_us",json_real(g_array_index(samples,Count,(samples->len*95-1)/100)/1e3));
            put(result,"p99_us",json_real(g_array_index(samples,Count,(samples->len*99-1)/100)/1e3));
            put(trial,layouts[a],result);
        }
        require(!target || MIN(prior[0],prior[1])<target,"excess timing passes");
        Json *d=get(trial,"shared"), *ref=get(trial,"independent");
        put(trial,"throughput_ratio",json_real(numeric(d,"work_per_second")/numeric(ref,"work_per_second")));
        put(trial,ratio_key,json_real(numeric(d,"p99_us")/numeric(ref,"p99_us")));
        put(trial,"overlap_observed",json_boolean(integer(d,"overlapping_reads")>0));
        /* Relative performance and overlapping loads do not count lock waits. */
        record_qualification(trial,(Qualification){-1,-1});
        add(trials,trial);
    }
    Json *report=json_pack("{s:o,s:s,s:s,s:s}","individual",trials,"unit",sql?"rows/s":"touches/s",
                           cfg.sparse?"sparse_latency":"dense_latency",sample_unit,"policy_comparison","not_run");
    Json *config=json_object_get(info,"readers");
    if (target) put(report,"min_timed_ms",json_integer(target/1000000));
    if (config) put(report,"readers",json_incref(config));
    const char *metrics[]={"work_per_second","cpu_ms","p95_us","p99_us","full_work_per_second","full_cpu_ms","minor",
                           "minor_per_region","new_ptes_per_region"};
    for (int a=0;a<2;a++) {
        g_autoptr(Json) arm=json_array();
        json_array_foreach(trials,i,p) add(arm,json_incref(get(p,layouts[a])));
        put(report,layouts[a],repetition_statistics(arm,metrics,G_N_ELEMENTS(metrics)-(cfg.holes ? 0 : 2)));
    }
    const char *ratios[]={"throughput_ratio",ratio_key};
    put(report,"shared_over_independent",repetition_statistics(trials,ratios,G_N_ELEMENTS(ratios)));
    summarize_qualification(report,trials);
    return report;
}

static void print_results(const char *name,const Json *report)
{
    Json *sparse=json_object_get(report,"sparse_latency");
    printf("%s   %s   summed worker CPU   %s %s latency\n",name,string(report,"unit"),
           sparse?"sparse":"dense",sparse?json_string_value(sparse):string(report,"dense_latency"));
    for (int a=0;a<2;a++) {
        Json *row; size_t i;
        json_array_foreach(get(report,"individual"),i,row) {
            Json *s=get(row,layouts[a]);
            if (json_object_get(row,"timing_passes"))
                printf("  %"JSON_INTEGER_FORMAT" scans, %.3f ms total\n",
                       integer(row,"timing_passes"),integer(s,"elapsed_ns")/1e6);
            printf("  %zu %-11s %10.0f  %7.3f ms   p95 %6.2f us   p99 %6.2f us\n",i+1,layouts[a],
                   numeric(s,"work_per_second"),numeric(s,"cpu_ms"),numeric(s,"p95_us"),numeric(s,"p99_us"));
        }
        print_metric_statistics(get(report,layouts[a]));
    }
    puts("Shared / independent");
    print_metric_statistics(get(report,"shared_over_independent"));
}

static const Measurement mixed={
    .name="pte_lock_contention", .repeatable=true,
    .resolve=resolve, .run=run, .summarize=summarize_pairs, .print=print_results,
    .events=(const char *const[]){"pte_readers","pte_pair","mapping_helper",NULL},
    .parameters=(const Parameter[]){{"budget-max","resources.memory_budget.max"},
        {"budget-min","resources.memory_budget.min"},{"ram-fraction","resources.memory_budget.fraction_of_ram"},
        {"mapping-sharing","mapping_sharing"},
        {"latency-passes","latency_passes"},{"dense-readers","readers.dense"},
        {"sparse-readers","readers.sparse"},{"sparse-vma-pages","readers.sparse_vma_pages"},
        {"arrival","readers.arrival"},{"stagger-ns","readers.stagger_ns"},
        {"stagger-order","readers.stagger_order"},{"stagger-seed","readers.stagger_seed"},{NULL,NULL}},
};
REGISTER_MEASUREMENT(mixed);
