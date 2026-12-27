#include "hb.h"

/* Some guests expose package and core IDs only in /proc/cpuinfo. */
static Json *reader_topology(const Json *host)
{
    g_autoptr(Json) topology=json_object();
    g_autofree char *raw=read_optional("/proc/cpuinfo");
    g_auto(GStrv) blocks=g_strsplit(raw ? raw : "","\n\n",-1);
    for (char **b=blocks;*b;b++) {
        int cpu=-1,pkg=-1,core=-1;
        g_auto(GStrv) lines=g_strsplit(*b,"\n",-1);
        for (char **p=lines;*p;p++) {
            if (sscanf(*p,"processor : %d",&cpu)==1) continue;
            if (sscanf(*p,"physical id : %d",&pkg)==1) continue;
            (void)sscanf(*p,"core id : %d",&core);
        }
        if (cpu>=0 && pkg>=0 && core>=0) {
            g_autofree char *id=g_strdup_printf("%d",cpu);
            put(topology,id,json_pack("[i,i]",pkg,core));
        }
    }
    Json *cpus=json_array(), *v;
    size_t i;
    json_array_foreach(get(host,"allowed_cpus"),i,v) {
        Count cpu=json_integer_value(v);
        g_autofree char *dir=g_strdup_printf("/sys/devices/system/cpu/cpu%d/topology",(int)cpu);
        g_autofree char *pp=g_build_filename(dir,"physical_package_id",NULL);
        g_autofree char *cp=g_build_filename(dir,"core_id",NULL);
        Count pkg,core;
        if (!try_read_count(pp,&pkg) || !try_read_count(cp,&core) || pkg<0 || core<0) {
            g_autofree char *id=g_strdup_printf("%d",(int)cpu);
            if (json_unpack(json_object_get(topology,id),"[I,I]",&pkg,&core))
                pkg=core=-1;
        }
        add(cpus,json_pack("{s:O,s:I,s:I}","cpu",v,"package_id",pkg,"core_id",core));
    }
    return cpus;
}

/* The host lists allowed CPUs in ascending order. Preserve the order
 * in which cores first appear, regardless of sibling numbering. */
static Json *placement(Json *topology, Count threads)
{
    Count logical=json_array_size(topology);
    require(logical>0 && threads>0 && threads<G_MAXINT,"invalid reader placement size");
    g_autoptr(Json) groups=json_object(), order=json_array();
    bool complete=true;
    Count previous=-1;
    Json *entry,*siblings;
    size_t i;
    json_array_foreach(topology,i,entry) {
        Count cpu=integer(entry,"cpu"),pkg=integer(entry,"package_id"),core=integer(entry,"core_id");
        require(cpu>previous && cpu<G_MAXINT && ((core>=0 && pkg>=0) || (core==-1 && pkg==-1)),
                "invalid reader CPU topology");
        previous=cpu;
        /* Unidentified CPUs remain usable, without claiming core counts. */
        if (core<0) complete=false;
        g_autofree char *key=g_strdup_printf("%" JSON_INTEGER_FORMAT "/%" JSON_INTEGER_FORMAT,
                                             pkg,core<0 ? cpu : core);
        siblings=json_object_get(groups,key);
        if (!siblings) {
            siblings=json_array();
            put(groups,key,siblings);
        }
        add(siblings,json_integer(cpu));
    }
    for (size_t depth=0; json_array_size(order)<(size_t)logical; depth++) {
        const char *key;
        json_object_foreach(groups,key,siblings) {
            Json *cpu=json_array_get(siblings,depth);
            if (cpu) add(order,json_incref(cpu));
        }
    }
    Count cores=json_object_size(groups);
    Json *cpus=json_array();
    for (Count t=0;t<threads;t++) add(cpus,json_incref(json_array_get(order,t%logical)));
    return json_pack("{s:s,s:O,s:I,s:o,s:o,s:I,s:I,s:b,s:o}",
        "placement_policy",complete ? "core_first" : "core_first_best_effort",
        "cpu_topology",topology,"logical_cpus",logical,
        "physical_cores",complete ? json_integer(cores) : json_null(),
        "physical_cores_used",complete ? json_integer(MIN(threads,cores)) : json_null(),
        "logical_cpus_used",MIN(threads,logical),"threads",threads,
        "oversubscribed",threads>logical,"reader_cpus",cpus);
}

void resolve_mapping_readers(Case *c,Json *host)
{
    Json *mapping=get(c->plan,"mapping"), *job=get(get(c->plan,"workloads"),"sparse");
    if (!json_object_get(mapping,"threads")) return;
    Count n=integer(mapping,"threads"),limit;
    require(n>=1 && n<G_MAXINT,"--threads must be positive and fit the reader barrier");
    require(!strcmp(string(job,"generator"),"mmap_workload") && !json_object_get(job,"page_order") &&
            !json_object_get(job,"pte_layout") && !json_object_get(job,"sparse_pattern") &&
            !json_object_get(job,"tile_pattern"),"unsupported threaded reader");
    if (!json_array_size(get(host,"allowed_cpus"))) return; /* Already inapplicable. */
    if (try_read_count("/proc/sys/kernel/threads-max",&limit) && n>limit) {
        Json *app=get(c->plan,"applicability");
        put(app,"status",json_string("unsupported"));
        add(get(app,"reasons"),json_string("reader count exceeds the kernel thread limit"));
        return;
    }
    g_autoptr(Json) topology=reader_topology(host);
    Json *plan=placement(topology,n);
    put(c->plan,"reader_placement",plan);
    Json *cpus=get(plan,"reader_cpus");
    json_object_set(job,"cpu",json_array_get(cpus,0));
    if (n>1) json_object_set(job,"reader_cpus",cpus);
}

/* Replay from the recorded affinity, never from the analysis machine. */
void check_mapping_placement(const Json *first, Count readers)
{
    Json *plan=json_object_get(first,"reader_placement");
    Json *cpus=json_object_get(first,"reader_cpus");
    if (!plan) {
        /* Historical parallel scans only allowed increasing CPU IDs. */
        Count previous=-1;
        for (size_t i=0;i<json_array_size(cpus);i++) {
            Count cpu=json_integer_value(json_array_get(cpus,i));
            require(cpu>previous,"invalid legacy reader placement");
            previous=cpu;
        }
        return;
    }
    g_autoptr(Json) expected=placement(get(plan,"cpu_topology"),readers);
    require(json_equal(expected,plan) && (readers==1 || json_equal(get(plan,"reader_cpus"),cpus)),
            "reader placement disagrees with CPU topology");
}
