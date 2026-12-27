#include "hb.h"
#include <sched.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>

Json *limit_value(rlim_t n)
{
    if (n==RLIM_INFINITY) return json_string("unlimited");
    if ((uintmax_t)n>INT64_MAX) return json_sprintf("%" PRIuMAX,(uintmax_t)n);
    return json_integer((Count)n);
}

Json *process_resource_limits(void)
{
    static const struct { int resource; const char *name; } recorded[]={
        {RLIMIT_NOFILE,"nofile"},{RLIMIT_AS,"as"},{RLIMIT_DATA,"data"},{RLIMIT_STACK,"stack"},
        {RLIMIT_FSIZE,"fsize"},{RLIMIT_CPU,"cpu"},{RLIMIT_NPROC,"nproc"},{RLIMIT_MEMLOCK,"memlock"},
        {RLIMIT_CORE,"core"}
    };
    Json *limits=json_object();
    for (size_t i=0;i<G_N_ELEMENTS(recorded);i++) {
        struct rlimit actual;
        if (getrlimit(recorded[i].resource,&actual)) fail("read %s limit: %s",recorded[i].name,strerror(errno));
        put(limits,recorded[i].name,json_pack("{s:o,s:o}","soft",limit_value(actual.rlim_cur),
                                              "hard",limit_value(actual.rlim_max)));
    }
    return limits;
}

static Json *command_array(char **argv, const char *key)
{
    g_autofree char *out = command_output(argv);
    json_error_t err;
    g_autoptr(Json) doc = json_loads(out, 0, &err);
    if (!doc || !json_is_array(json_object_get(doc, key))) fail("invalid %s output", argv[0]);
    return json_incref(get(doc, key));
}

Count scratch_free_bytes(const char *scratch)
{
    struct statvfs fs;
    if (statvfs(scratch,&fs)) fail("statvfs %s: %s",scratch,strerror(errno));
    return (Count)(fs.f_bavail*fs.f_frsize);
}

static Json *storage(const char *scratch)
{
    char *find[] = {"findmnt","-J","-o","TARGET,SOURCE,FSTYPE,OPTIONS,MAJ:MIN","-T",(char *)scratch,NULL};
    g_autoptr(Json) mounts = command_array(find, "filesystems");
    Json *mount = json_array_get(mounts, 0);
    const char *id = string(mount, "maj:min");
    g_autofree char *device = g_build_filename("/dev/block", id, NULL);
    if (access(device, F_OK)) {
        g_autofree char *sys = g_build_filename("/sys/dev/block", id, NULL);
        g_autofree char *real = realpath(sys, NULL);
        if (real) {
            g_autofree char *name = g_path_get_basename(real);
            g_free(device);
            device = g_build_filename("/dev", name, NULL);
        }
    }
    char *ls[] = {"lsblk","-J","-b","-s","-o","NAME,MAJ:MIN,TYPE,SIZE,ROTA,TRAN,MODEL",device,NULL};
    Json *devices = access(device,F_OK) ? json_array() : command_array(ls, "blockdevices");
    Json *result = json_pack("{s:s,s:I,s:O,s:o}", "path",scratch,"free_bytes",scratch_free_bytes(scratch),
                             "mount",mount,"devices",devices);
    g_autofree char *sys = g_build_filename("/sys/dev/block",id,NULL);
    g_autofree char *partition = g_build_filename(sys,"partition",NULL);
    g_autofree char *link = g_build_filename(sys,access(partition,F_OK) ? "." : "..","bdi",NULL);
    g_autofree char *bdi = realpath(link,NULL);
    if (bdi) {
        g_autofree char *id_name = g_path_get_basename(bdi);
        g_autofree char *dir = g_build_filename("/sys/class/bdi",id_name,NULL);
        g_autofree char *knob = g_build_filename(dir,"read_ahead_kb",NULL);
        if (!access(knob,R_OK))
            put(result,"bdi",json_pack("{s:s,s:s,s:I}","id",id_name,"directory",dir,
                                      "initial_read_ahead_kb",read_count(knob)));
    }
    return result;
}

static void discover_cpus(Json *host)
{
    int capacity = MAX(128, sysconf(_SC_NPROCESSORS_CONF));
    cpu_set_t *mask;
    for (;;) {
        mask = CPU_ALLOC(capacity);
        require(mask != NULL, "allocate CPU affinity mask");
        if (!sched_getaffinity(0, CPU_ALLOC_SIZE(capacity), mask)) break;
        CPU_FREE(mask);
        if (errno != EINVAL || capacity > G_MAXINT/2) fail("sched_getaffinity: %s", strerror(errno));
        capacity *= 2;
    }
    Json *allowed = json_array(), *preferred = json_array();
    g_autoptr(Json) siblings = json_array();
    g_autoptr(GHashTable) cores = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (int i = 0; i < capacity; i++) {
        if (!CPU_ISSET_S(i, CPU_ALLOC_SIZE(capacity), mask)) continue;
        g_autofree char *base = g_strdup_printf("/sys/devices/system/cpu/cpu%d/topology",i);
        g_autofree char *pp = g_build_filename(base,"physical_package_id",NULL);
        g_autofree char *cp = g_build_filename(base,"core_id",NULL);
        g_autofree char *pkg = read_optional(pp), *core = read_optional(cp);
        char *key = core ? g_strdup_printf("%s/%s",pkg ? pkg : "",core) : g_strdup_printf("cpu/%d",i);
        add(allowed, json_integer(i));
        add(g_hash_table_add(cores,key) ? preferred : siblings,json_integer(i));
    }
    CPU_FREE(mask);
    json_array_extend(preferred,siblings);
    put(host,"allowed_cpus",allowed);
    put(host,"preferred_cpus",preferred);
    put(host,"logical_cpus",json_integer(sysconf(_SC_NPROCESSORS_CONF)));
}

void discover_memory(Json *h)
{
    g_autoptr(Json) mem = counters("/proc","meminfo");
    Count ram = integer(mem,"MemTotal")*1024, limit = -1;
    Count available=integer(mem,"MemAvailable")*1024, cache_capacity=available;
    g_autofree char *cg = cgroup_path();
    g_autofree char *ancestor = g_strdup(cg);
    for (;;) {
        g_autofree char *file = g_build_filename(ancestor,"memory.max",NULL);
        g_autofree char *v = read_optional(file);
        if (v && strcmp(v,"max")) {
            Count n = g_ascii_strtoll(v,NULL,10);
            if (limit < 0 || n < limit) limit = n;
            g_autofree char *p=g_build_filename(ancestor,"memory.current",NULL);
            g_autofree char *current=read_optional(p);
            g_autofree char *sp=g_build_filename(ancestor,"memory.stat",NULL);
            g_autofree char *stat=read_optional(sp);
            Count room=n;
            if (current && stat) {
                g_autoptr(Json) stats=parse_counters(stat);
                Count file_lru=json_integer_value(json_object_get(stats,"inactive_file"))+
                               json_integer_value(json_object_get(stats,"active_file"));
                Count other=MAX((Count)0,g_ascii_strtoll(current,NULL,10)-file_lru);
                room=MAX((Count)0,n-other);
            }
            cache_capacity=MIN(cache_capacity,room);
        }
        if (!strcmp(ancestor,"/sys/fs/cgroup")) break;
        char *parent = g_path_get_dirname(ancestor);
        require(strcmp(parent,ancestor) != 0, "invalid cgroup v2 path");
        g_free(ancestor);
        ancestor = parent;
    }
    put(h,"ram_bytes",json_integer(ram));
    put(h,"available_memory_bytes",json_integer(available));
    put(h,"warm_cache_capacity_bytes",json_integer(cache_capacity));
    put(h,"effective_ram_bytes",json_integer(limit < 0 ? ram : MIN(ram,limit)));
    put(h,"ancestor_memory_max_bytes",limit < 0 ? json_null() : json_integer(limit));
}

Json *host_resources(const char *scratch)
{
    struct utsname u;
    if (uname(&u)) fail("uname: %s",strerror(errno));
    Json *h = json_pack("{s:s,s:s,s:s,s:i}", "host",u.nodename,"kernel",u.release,
                        "architecture",u.machine,"userspace_bits",(int)(8*sizeof(void *)));
    discover_memory(h);
    put(h,"base_page_bytes",json_integer(sysconf(_SC_PAGESIZE)));
    g_autofree char *window = read_optional("/sys/kernel/debug/fault_around_bytes");
    put(h,"native_window_bytes",window ? json_integer(g_ascii_strtoll(window,NULL,10)) : json_null());
    g_autofree char *thp = read_optional("/sys/kernel/mm/transparent_hugepage/enabled");
    put(h,"thp",json_string(thp ? thp : "unavailable"));
    discover_cpus(h);
    put(h,"scratch",storage(scratch));
    return h;
}
