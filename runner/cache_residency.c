#include "hb.h"
#include "../workloads/generators/cache_residency.h"
#include <sched.h>

enum { PAGE_BYTES=4096, GROUP_BYTES=RESIDENCY_GROUP*PAGE_BYTES, MAX_BYTES=16*1024*1024 };
#define NUMPY_COLUMN "numpy_cache_column"

static const char *generator(const Case *c)
{
    return string(get(get(c->plan,"workloads"),"reader"),"generator");
}

static bool mixed(const Json *cache)
{
    return residency_mixed(string(cache,"layout"));
}

static Count validate(const Json *cache,const char *advice)
{
    require(!strcmp(advice,"random") || !strcmp(advice,"normal"),"use random or normal mapping advice");
    require(residency_layout(string(cache,"layout")),
            "use prefix, center, suffix, dispersed, random, variable or phased");
    require(integer(cache,"seed")>=0,"negative cache seed");
    if (mixed(cache)) {
        require(!json_object_get(cache,"resident_pages"),"mixed residency uses all five densities");
        return 0; /* The worker reads the density schedule instead of a fixed k. */
    }
    if (!g_strcmp0(json_string_value(json_object_get(cache,"resident_pages")),"balanced")) return -1;
    Count k=integer(cache,"resident_pages");
    require(k>=0 && k<=RESIDENCY_GROUP && k%4==0,"use 0, 4, 8, 12 or 16 resident pages");
    return k;
}

static const char *mapping_advice(const Case *c)
{
    return string(get(c->plan,"mapping"),"advice");
}

/* Keep a saved layout override usable as a complete input. Only drop
 * inherited fields. An explicit incompatible option is a configuration error. */
static void normalize(Json *plan,const Json *config,const Json *args)
{
    Json *cache=get(plan,"cache"), *requested=json_object_get(config,"cache");
    if (mixed(cache)) {
        if (!json_object_get(requested,"resident_pages") && !json_object_get(args,"resident-pages"))
            json_object_del(cache,"resident_pages");
        if (!json_object_get(cache,"profile_windows")) put(cache,"profile_windows",json_true());
    } else {
        if (!json_object_get(cache,"resident_pages")) put(cache,"resident_pages",json_string("balanced"));
        if (!json_object_get(requested,"profile_windows") && !json_object_get(args,"profile-windows"))
            json_object_del(cache,"profile_windows");
    }
}

static void resolve(Case *c,Json *host)
{
    bool numpy=!strcmp(generator(c),NUMPY_COLUMN);
    require((numpy || !strcmp(generator(c),"cache_residency")) &&
            numpy==g_str_has_prefix(string(c->plan,"name"),"numpy_"),"invalid cache reader");
    Json *cache=get(c->plan,"cache");
    validate(cache,mapping_advice(c));
    Json *profile=json_object_get(cache,"profile_windows");
    require(!profile || (json_is_boolean(profile) && (mixed(cache) || json_is_false(profile))),
            "window profiling requires variable or phased residency");
    Json *budget=get(get(c->plan,"resources"),"memory_budget"), *scratch=get(host,"scratch");
    Count min=capacity(string(budget,"min")),max=capacity(string(budget,"max"));
    require(min>=GROUP_BYTES && max>=min && max<=MAX_BYTES && !(min%GROUP_BYTES) && !(max%GROUP_BYTES),
            "use file limits from 64 KiB through 16 MiB in 64 KiB increments");
    Count bytes=MIN(max,fraction(integer(host,"effective_ram_bytes"),budget,"fraction_of_ram",GROUP_BYTES));
    require(!mixed(cache) || max>=RESIDENCY_LEVELS*GROUP_BYTES,
            "mixed residency needs at least five 16-page groups");
    Json *cpus=get(host,"preferred_cpus");
    Count cpu=json_integer_value(json_array_get(cpus,0));
    const char *fs=string(get(scratch,"mount"),"fstype");
    const char *reason=NULL;
    if (integer(host,"base_page_bytes")!=PAGE_BYTES || integer(host,"userspace_bits")!=64)
        reason="requires 4 KiB pages and 64-bit userspace";
    else if (!json_array_size(cpus) || cpu<0 || cpu>=CPU_SETSIZE) reason="no usable CPU";
    else if (geteuid() || access("/proc/kpageflags",R_OK)) reason="requires privileged PFN inspection";
    else if (!strcmp(fs,"tmpfs") || !strcmp(fs,"ramfs")) reason="choose a disk-backed scratch filesystem";
    else if (bytes<min || (mixed(cache) && bytes<RESIDENCY_LEVELS*GROUP_BYTES) ||
             integer(host,"warm_cache_capacity_bytes")<2*bytes)
        reason="insufficient memory for controlled cache preparation";
    else if (integer(scratch,"free_bytes")<bytes+GROUP_BYTES) reason="insufficient scratch filesystem space";
    put(c->plan,"resolved",json_pack("{s:I,s:I,s:I,s:i}","file_bytes",bytes,"pages",bytes/PAGE_BYTES,
                                    "cpu",cpu,"group_pages",RESIDENCY_GROUP));
    put(c->plan,"host",json_incref(host));
    applicability(c,reason?"unsupported":"ready",reason);
}

static Json *response(Worker *w)
{
    g_autofree char *line=worker_line(w,"page-cache reader",240);
    Json *row=json_loads(line,JSON_REJECT_DUPLICATES,NULL);
    require(json_is_object(row),"invalid page-cache reader response");
    return row;
}

/* Fixed-work repetitions replay exactly the same density and mask sequence.
 * A duration diagnostic has no prescribed pass count. Cycle balanced triples. */
static Count scan_density(const Json *cache,Count k,unsigned pass,unsigned passes)
{
    if (k>=0) return k;
    return residency_density(integer(cache,"seed"),pass,passes ? passes : 3*(pass/3+1));
}

static void read_scan(Case *c,Worker *w,const Json *cache,Count k,unsigned index,unsigned pass,bool profile)
{
    unsigned level=scan_density(cache,k,pass,c->passes);
    Count seed=pass_seed(integer(cache,"seed"),pass);
    send_command(w,"%s %u %" JSON_INTEGER_FORMAT " %u",string(cache,"layout"),level,seed,profile?2u:0u);
    Json *prepared=response(w);
    Json *before=mapping_reclaim_snapshot();
    send_command(w,"go");
    Json *row=response(w);
    put(row,"after",mapping_reclaim_snapshot());
    put(row,"before",before);
    put(row,"event",json_string(profile?"cache_profile":"cache_scan"));
    put(row,"repetition",json_integer(index));
    put(row,"initial",prepared);
    if (!profile) account_scan(c,row);
    emit(c,row);
}

static void run(Case *c)
{
    Json *cfg=get(c->plan,"resolved"), *cache=get(c->plan,"cache");
    g_autofree char *binary=g_build_filename(c->opt->build,generator(c),NULL);
    g_autofree char *path=g_build_filename(c->work,"raster",NULL);
    g_autofree char *pages=g_strdup_printf("%d",(int)integer(cfg,"pages"));
    g_autofree char *cpu=g_strdup_printf("%d",(int)integer(cfg,"cpu"));
    g_autofree char *version=NULL;
    if (!strcmp(generator(c),NUMPY_COLUMN)) {
        char *args[]={binary,"--version",NULL};
        version=command_output(args);
    }
    const char *advice=mapping_advice(c);
    Count k=validate(cache,advice);
    char *args[]={binary,path,pages,cpu,(char *)advice,NULL};
    Worker w=spawn_worker(args);
    Json *info=response(&w);
    require(integer(info,"pid")==w.pid && integer(info,"pages")==integer(cfg,"pages") &&
            integer(info,"cpu")==integer(cfg,"cpu") && !strcmp(string(info,"advice"),advice),
            "wrong reader identity, file geometry or mapping advice");
    put(info,"event",json_string("cache_reader"));
    put(info,"schedule_version",json_integer(2));
    put(info,"cache",json_incref(cache));
    put(info,"generator",json_string(generator(c)));
    if (version) put(info,"numpy_version",json_string(g_strstrip(version)));
    emit(c,info);
    /* Warm the entire command and reduction path before counting worker faults. */
    send_command(&w,"contiguous 16 0 0");
    json_decref(response(&w));
    send_command(&w,"go");
    json_decref(response(&w));
    unsigned pass=0;
    for (unsigned i=1;scan_pending(c,i-1);i++) {
        read_scan(c,&w,cache,k,i,pass,false);
        pass++;
        if (c->passes ? pass==c->passes : !c->timed_ns) pass=0;
    }
    /* Keep the reduction intact during all scored passes. Only the optional
     * diagnostic times individual windows, after the final measurement. */
    if (json_is_true(json_object_get(cache,"profile_windows")))
        read_scan(c,&w,cache,k,1,0,true);
    finish_worker(&w);
}

/* Normal readahead may create a multi-page cache folio. Its base pages
 * still have to be present, consecutive, aligned and counted exactly once. */
static Count check_folios(const Json *scan,Count pages,bool normal)
{
    Count base=integer(scan,"final_mapped_order0"), end=0, compound=0;
    Json *large=json_object_get(scan,"large"), *extent;
    require(base>=0 && base<=pages && (normal || base==pages),"invalid base-page folio count");
    if (!large && !normal) return 0; /* Original order-0 archive. */
    require(json_is_array(large),"missing folio extents");
    size_t i;
    json_array_foreach(large,i,extent) {
        Json *at=json_array_get(extent,0), *length=json_array_get(extent,1);
        require(json_array_size(extent)==2 && json_is_integer(at) && json_is_integer(length),
                "invalid folio extent");
        Count start=json_integer_value(at), n=json_integer_value(length);
        require(n>1 && n<512 && !(n&(n-1)) && start>=end && start<=pages-n && !(start%n),
                "overlapping, misaligned or out-of-range folio");
        end=start+n;
        compound+=n;
    }
    require(base+compound==pages,"incomplete final mapping");
    return compound;
}

/* Sum work within a measurement before taking statistics across independent
 * repetitions. A pass is a workload unit, never a statistical replicate. */
typedef struct {
    Count scans,touches,cpu,elapsed,minor,major,bytes;
} Totals;

static void accumulate(Totals *t,const Json *row,Count pages)
{
    t->scans++;
    t->touches+=pages;
    Count *totals[]={&t->cpu,&t->elapsed,&t->minor,&t->major,&t->bytes};
    const char *keys[]={"cpu_ns","elapsed_ns","minor","major","read_bytes"};
    for (size_t i=0;i<G_N_ELEMENTS(keys);i++) {
        Count v=integer(row,keys[i]);
        require(v>=0 && v<=G_MAXINT64-*totals[i],"cache scan counter overflow");
        *totals[i]+=v;
    }
}

static void finish_totals(Json *rows,Totals *t,Count measurement)
{
    add(rows,json_pack("{s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:f,s:f}",
        "measurement",measurement,"scans",t->scans,"touches",t->touches,
        "cpu_ns",t->cpu,"elapsed_ns",t->elapsed,"minor",t->minor,"major",t->major,"read_bytes",t->bytes,
        "cpu_ns_per_touch",(double)t->cpu/t->touches,"elapsed_ns_per_touch",(double)t->elapsed/t->touches));
    *t=(Totals){0};
}

static Json *total_report(Json *rows)
{
    const char *keys[]={"cpu_ns_per_touch","elapsed_ns_per_touch","cpu_ns","elapsed_ns","minor","major","read_bytes"};
    return json_pack("{s:O,s:o}","individual",rows,"statistics",repetition_statistics(rows,keys,G_N_ELEMENTS(keys)));
}

static Json *profile_summary(Json *scan,const uint16_t *masks,Count groups)
{
    Json *times=get(scan,"window_cpu_ns");
    require((Count)json_array_size(times)==groups,"incomplete window profile");
    Count windows[5]={0},cpu[5]={0},remaining=integer(scan,"cpu_ns");
    for (Count j=0;j<groups;j++) {
        unsigned d=__builtin_popcount(masks[j])/4;
        Json *value=json_array_get(times,j);
        Count ns=json_integer_value(value);
        require(json_is_integer(value) && ns>0 && ns<=remaining,"invalid window CPU duration");
        remaining-=ns;
        windows[d]++;
        cpu[d]+=ns;
    }
    Json *by_level=json_object();
    for (unsigned j=0;j<RESIDENCY_LEVELS;j++) {
        char key[4];
        snprintf(key,sizeof(key),"%u",4*j);
        require(windows[j]>0,"missing window density");
        put(by_level,key,json_pack("{s:I,s:I,s:f}","windows",windows[j],"cpu_ns",cpu[j],
                                   "cpu_ns_per_touch",(double)cpu[j]/(windows[j]*RESIDENCY_GROUP)));
    }
    return by_level;
}

static Json *summarize_scans(const Json *events,Count repetitions)
{
    Json *info=get(events,"cache_reader"), *scans=get(events,"cache_scan");
    require(repetitions>0 && json_array_size(info)==1 && (Count)json_array_size(scans)==repetitions,
            "incomplete cache scans");
    Json *meta=json_array_get(info,0), *cache=get(meta,"cache");
    const char *advice=json_object_get(meta,"advice") ? string(meta,"advice") : "random";
    bool normal=!strcmp(advice,"normal"), current=json_object_get(meta,"schedule_version")!=NULL;
    Count pages=integer(meta,"pages"), k=validate(cache,advice);
    require(current ? integer(meta,"schedule_version")==2 : k>=0 && strcmp(string(cache,"layout"),"phased"),
            "unknown cache schedule version");
    require(pages>=RESIDENCY_GROUP && pages<=MAX_BYTES/PAGE_BYTES && !(pages%RESIDENCY_GROUP) &&
            integer(meta,"base")>0 && !(integer(meta,"base")%(2*1024*1024)) &&
            integer(meta,"pid")>0 && integer(meta,"cpu")>=0,"invalid cache reader geometry");
    const char *name=string(meta,"generator");
    require(!strcmp(name,"cache_residency") ||
            (!strcmp(name,NUMPY_COLUMN) && *string(meta,"numpy_version")),"unknown cache reader");
    Count groups=pages/RESIDENCY_GROUP;
    require(!mixed(cache) || groups>=RESIDENCY_LEVELS,"incomplete residency mixture");
    bool profile=json_is_true(json_object_get(cache,"profile_windows"));
    Json *profiles=json_object_get(events,"cache_profile");
    require(json_array_size(profiles)==(size_t)profile && (!profile || (current && mixed(cache))),
            "inconsistent cache window profile");
    g_autofree uint16_t *masks=g_new(uint16_t,groups);
    Count levels[RESIDENCY_LEVELS]={0};
    Count ms=json_integer_value(json_object_get(events,"min_timed_ms"));
    Count passes=json_integer_value(json_object_get(events,"passes"));
    if (!passes && (!current || !ms)) passes=1;
    Json *trials=json_array();
    g_autoptr(Json) aggregate=json_array(), densities=json_object();
    g_autoptr(Json) diagnostic=NULL;
    Totals all={0},buckets[RESIDENCY_LEVELS]={0};
    Count measurement=1;
    for (Count i=0;i<repetitions+profile;i++) {
        bool extra=i==repetitions;
        Json *s=extra ? json_array_get(profiles,0) : json_array_get(scans,i);
        Count pass=extra ? 0 : all.scans;
        Count seed=pass_seed(integer(cache,"seed"),pass);
        unsigned density=scan_density(cache,k,pass,passes);
        Count warm=residency_masks(masks,groups,string(cache,"layout"),density,seed);
        Count cold=pages-warm;
        g_autoptr(GString) expected=g_string_new(NULL);
        for (Count j=0;j<groups;j++) {
            g_string_append_printf(expected,"%04x",masks[j]);
            if (current ? !extra : !i) levels[__builtin_popcount(masks[j])/4]++;
        }
        Json *initial=get(s,"initial"),*before=get(s,"before");
        require(integer(s,"repetition")== (extra ? 1 : i+1) && integer(initial,"resident")==warm &&
                integer(initial,"present")==0 && !strcmp(string(initial,"mask"),expected->str),
                "cache mask, initial PTEs or repetition mismatch");
        Count compound=check_folios(s,pages,normal);
        require(integer(s,"checksum")==page_sum(pages) &&
                integer(s,"cpu_ns")>0 && integer(s,"elapsed_ns")>0,"invalid cache scan");
        Count major=integer(s,"major");
        require((normal ? (major>=(cold>0) && major<=cold) : major==cold) && integer(s,"minor")>=0 &&
                integer(s,"inblock")==cold*8 && integer(s,"read_bytes")==cold*PAGE_BYTES,
                "unexpected cache misses or task storage input");
        require(integer(before,"pgscan_anon")>=0 && integer(before,"pgscan_file")>=0 &&
                integer(before,"pgsteal_file")>=0 && integer(before,"pgsteal_anon")>=0 &&
                json_equal(before,get(s,"after")),"host reclaim during cache scan");
        if (extra) {
            diagnostic=profile_summary(s,masks,groups);
            continue;
        }
        require(!json_object_get(s,"window_cpu_ns"),"profiling in scored cache scan");
        Json *trial=json_deep_copy(s);
        json_object_del(trial,"initial");
        put(trial,"pages",json_integer(pages));
        put(trial,"initial_resident_pages",json_integer(warm));
        put(trial,"large_folio_pages",json_integer(compound));
        put(trial,"cpu_ns_per_touch",json_real((double)integer(s,"cpu_ns")/pages));
        put(trial,"elapsed_ns_per_touch",json_real((double)integer(s,"elapsed_ns")/pages));
        /* Completion and exact demand alone cannot attribute a width penalty. */
        record_qualification(trial,(Qualification){-1,-1});
        add(trials,trial);
        if (current) {
            put(trial,"measurement",json_integer(measurement));
            put(trial,"pass",json_integer(pass+1));
            if (!mixed(cache)) {
                put(trial,"resident_pages_per_window",json_integer(density));
                accumulate(&buckets[density/4],s,pages);
            }
        }
        accumulate(&all,s,pages);
        if (passes ? all.scans==passes : all.elapsed>=ms*1000000LL) {
            finish_totals(aggregate,&all,measurement);
            for (unsigned j=0;j<RESIDENCY_LEVELS;j++) if (buckets[j].scans) {
                char key[4];
                snprintf(key,sizeof(key),"%u",4*j);
                if (!json_object_get(densities,key)) put(densities,key,json_array());
                finish_totals(get(densities,key),&buckets[j],measurement);
            }
            measurement++;
        }
    }
    require(!all.scans,"incomplete cache measurement");
    const char *metrics[]={"cpu_ns_per_touch","elapsed_ns_per_touch","minor","major","read_bytes"};
    Json *report=json_pack("{s:O,s:o,s:o,s:s}","reader",meta,"individual",trials,
                           "statistics",repetition_statistics(trials,metrics,G_N_ELEMENTS(metrics)),
                           "policy_comparison","not_run");
    put(report,"windows_by_resident_pages",json_pack("{s:I,s:I,s:I,s:I,s:I}",
         "0",levels[0],"4",levels[1],"8",levels[2],"12",levels[3],"16",levels[4]));
    if (current) {
        put(report,"aggregate",total_report(aggregate));
        if (!mixed(cache)) {
            Json *by_level=json_object(), *rows;
            const char *key;
            json_object_foreach(densities,key,rows) put(by_level,key,total_report(rows));
            put(report,"by_resident_pages",by_level);
        }
        if (diagnostic) put(report,"diagnostic_cpu_by_resident_pages",g_steal_pointer(&diagnostic));
    }
    summarize_qualification(report,trials);
    return report;
}

static void print_cost(const char *label,const Json *result)
{
    Json *stats=get(result,"statistics");
    printf("  %-8s %6"JSON_INTEGER_FORMAT" %13.2f %14.2f %10.1f %10.1f %14.0f\n",label,
           integer(get(stats,"cpu_ns_per_touch"),"n"),numeric(get(stats,"cpu_ns_per_touch"),"median"),
           numeric(get(stats,"elapsed_ns_per_touch"),"median"),numeric(get(stats,"minor"),"median"),
           numeric(get(stats,"major"),"median"),numeric(get(stats,"read_bytes"),"median"));
}

static void show(const char *name,const Json *report)
{
    Json *reader=get(report,"reader"), *cache=get(reader,"cache");
    printf("%s   %s layout, %s advice\n",name,string(cache,"layout"),string(reader,"advice"));
    puts("  Initial       n  CPU ns/touch  Wall ns/touch      Minor      Major     Read bytes");
    Json *by_level=json_object_get(report,"by_resident_pages");
    Json *profile=json_object_get(report,"diagnostic_cpu_by_resident_pages");
    print_cost("All",get(report,"aggregate"));
    for (unsigned k=0;k<=16;k+=4) {
        char key[4],label[8];
        snprintf(key,sizeof(key),"%u",k);
        snprintf(label,sizeof(label),"%u%%",k*100/16);
        if (json_object_get(by_level,key)) print_cost(label,get(by_level,key));
        if (profile) printf("  Diagnostic %s: %.2f CPU ns/touch (unscored)\n",label,numeric(get(profile,key),"cpu_ns_per_touch"));
    }
    puts("  Medians across measurements. Fault and input counts are totals per measurement.");
    print_metric_statistics(get(get(report,"aggregate"),"statistics"));
}

static const Measurement residency={
    .name="cache_residency", .repeatable=true,
    .normalize=normalize, .resolve=resolve, .run=run, .summarize=summarize_scans, .print=show, .prints_batches=true,
    .events=(const char *const[]){"cache_reader","cache_scan","cache_profile",NULL},
    .parameters=(const Parameter[]){{"budget-min","resources.memory_budget.min"},
        {"budget-max","resources.memory_budget.max"},{"ram-fraction","resources.memory_budget.fraction_of_ram"},
        {"cache-layout","cache.layout"},{"profile-windows","cache.profile_windows"},{"resident-pages","cache.resident_pages"},{"seed","cache.seed"},
        {"advice","mapping.advice"},{NULL,NULL}},
};
REGISTER_MEASUREMENT(residency);
