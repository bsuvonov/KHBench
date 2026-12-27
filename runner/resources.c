#include "hb.h"
#include <math.h>

Count capacity(const char *s)
{
    char *end;
    errno = 0;
    Count n = g_ascii_strtoll(s,&end,10);
    Count unit = !strcmp(end,"MiB") ? (1LL << 20) : !strcmp(end,"GiB") ? (1LL << 30) : 0;
    if (!unit || n <= 0 || errno || n > G_MAXINT64/unit) fail("invalid capacity: %s",s);
    return n*unit;
}

/* Use the decimal ratio before rounding down to whole pages. A binary
 * approximation of 0.70 can otherwise lose a page at an exact boundary. */
Count fraction(Count bytes, const Json *obj, const char *key, Count alignment)
{
    double value = numeric(obj,key);
    require(value > 0 && value <= 1 && bytes >= 0 && alignment > 0, "invalid resource fraction or alignment");
    char buf[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_formatd(buf,sizeof(buf),"%.15g",value);
    unsigned long long numerator = 0;
    int decimals = 0;
    bool fractional = false;
    const char *p = buf;
    for (; *p && *p != 'e' && *p != 'E'; p++) {
        if (*p == '.') fractional = true;
        else {
            numerator = numerator*10 + (*p-'0');
            decimals += fractional;
        }
    }
    if (*p) decimals -= atoi(p+1);
    __uint128_t result = (__uint128_t)bytes*numerator;
    while (decimals-- > 0 && result) result /= 10;
    return (Count)result/alignment*alignment;
}

void applicability(Case *c, const char *status, const char *reason)
{
    Json *reasons = json_array();
    if (reason) add(reasons,json_string(reason));
    put(c->plan,"applicability",json_pack("{s:s,s:o}","status",status,"reasons",reasons));
}

static void needed(Json *reasons, bool ok, const char *reason)
{
    if (!ok) add(reasons,json_string(reason));
}

static bool requested(const Json *platform, const char *key, const char *value)
{
    return !g_strcmp0(json_string_value(json_object_get(platform,key)),value);
}

void resolve_mmap(Case *c, Json *host)
{
    Json *r = c->plan, *resources = get(r,"resources"), *platform = get(r,"platform");
    Json *policy = get(resources,"memory_budget"), *jobs = get(r,"workloads");
    require(!strcmp(string(policy,"source"),"auto"), "unknown budget source");
    Count minimum = capacity(string(policy,"min")), maximum = capacity(string(policy,"max"));
    require(minimum <= maximum, "minimum budget exceeds maximum");
    json_object_set(r,"host",host);
    c->page = integer(host,"base_page_bytes");
    Count scaled = fraction(integer(host,"effective_ram_bytes"),policy,"fraction_of_ram",c->page);
    Count budget = MIN(scaled,maximum);
    put(r,"memory_budget_bytes",json_integer(budget));
    Count native_bytes = json_integer_value(json_object_get(host,"native_window_bytes"));
    c->native = native_bytes/c->page;
    put(r,"native_window_pages",c->native ? json_integer(c->native) : json_null());
    Json *reasons = json_array();
    /* Historical cases selected MADV_RANDOM and inherited the device setting. */
    if (!json_object_get(r,"mapping")) put(r,"mapping",json_pack("{s:s}","advice","random"));
    if (!json_object_get(r,"readahead")) put(r,"readahead",json_pack("{s:s}","mode","device_default"));
    const char *advice = string(get(r,"mapping"),"advice");
    const char *ra = string(get(r,"readahead"),"mode");
    require(!strcmp(advice,"normal") || !strcmp(advice,"random"),"unknown file mapping advice");
    Json *recency = json_object_get(r,"recency");
    if (recency) require(json_is_boolean(get(recency,"expected_eligible")),"expected_eligible must be boolean");
    if (budget < minimum) {
        g_autofree char *why = g_strdup_printf("budget %" JSON_INTEGER_FORMAT " bytes is below the supported minimum %" JSON_INTEGER_FORMAT,budget,minimum);
        add(reasons,json_string(why));
    }
    needed(reasons,integer(host,"userspace_bits")==integer(platform,"userspace_bits"),"these large mmap fixtures require a 64-bit userspace");
    needed(reasons,json_array_size(get(host,"allowed_cpus"))>=json_object_size(jobs),"too few available CPUs for the requested workers");
    require(!strcmp(ra,"device_default"),"native measurements use current device readahead");
    require(!json_object_get(r,"prefault_pte") && !json_object_get(r,"arms") &&
            !json_object_get(r,"fault_around") && !json_object_get(r,"comparison") &&
            !json_object_get(r,"selected_arm") && !json_object_get(r,"selected_arms"),
            "policy overrides are not benchmark parameters");
    {
        Json *sparse = get(jobs,"sparse");
        if (!resolve_tile_geometry(c,sparse,budget,reasons)) {
            put(r,"applicability",json_pack("{s:s,s:o}","status","unsupported","reasons",reasons));
            return;
        }
        Count stride=integer(sparse,"stride_pages");
        require(stride>0 && stride<=G_MAXINT64/c->page,"invalid stride_pages");
        const char *order=json_object_get(sparse,"access_order") ? string(sparse,"access_order") : NULL;
        require(!order || !strcmp(order,"sequential") || !strcmp(order,"shuffled"),"unknown mmap access order");
        require(integer(sparse,"seed")>=0,"seed must be a nonnegative integer");
        if (!json_object_get(sparse,"sparse_pattern") && !json_object_get(sparse,"page_order") &&
            !json_object_get(sparse,"locality_schedule") &&
            g_strcmp0(json_string_value(json_object_get(sparse,"dense_pattern")),"variable_density")) {
            bool sampled=json_object_get(sparse,"dense_pattern") &&
                         (requested(sparse,"target_offset_pages","random") ||
                          requested(sparse,"target_offset_pages","aligned"));
            Count pos=sampled ? 0 : integer(sparse,"target_offset_pages");
            bool all=requested(sparse,"pages_per_region","all");
            Count density=all ? stride : integer(sparse,"pages_per_region");
            if (all) put(sparse,"pages_per_region",json_integer(density));
            require(pos >= 0 && pos < stride && density > 0 && density <= stride-pos,"sparse demand must fit within a stride");
        }
        size_t i = 0;
        Count warm = 0, anon = 0;
        const char *mode;
        Json *job;
        json_object_foreach(jobs,mode,job) {
            Json *cpu = json_array_get(get(host,"preferred_cpus"),i++);
            json_object_set(job,"cpu",cpu ? cpu : json_null());
            if (!strcmp(mode,"pressure")) {
                anon = fraction(budget,job,"anonymous_size_fraction",c->page);
                put(job,"anonymous_bytes",json_integer(anon));
            } else {
                Count bytes = fraction(budget,job,"file_size_fraction",!strcmp(mode,"sparse") ? stride*c->page : c->page);
                if (budget>=minimum && !bytes) fail("%s file is too small after rounding to whole strides or pages",mode);
                require(warm <= G_MAXINT64-bytes,"file footprint overflow");
                warm += bytes;
                put(job,"file_bytes",json_integer(bytes));
            }
        }
        require(warm <= G_MAXINT64-anon,"working size overflow");
        put(r,"warm_file_bytes",json_integer(warm));
        put(r,"working_bytes_with_pressure",json_integer(warm+anon));
        Json *scratch = get(host,"scratch");
        Count available = integer(scratch,"free_bytes");
        if (available <= warm) {
            g_autofree char *space = g_format_size_full(available,G_FORMAT_SIZE_IEC_UNITS);
            g_autofree char *files = g_format_size_full(warm,G_FORMAT_SIZE_IEC_UNITS);
            add(reasons,json_sprintf("insufficient scratch filesystem space at %s with %s available. "
                                     "This case requires more than %s. Select another filesystem with --scratch DIR",
                                     string(scratch,"path"),space,files));
        }
    }
    const char *status = json_array_size(reasons) ? "unsupported" : "ready";
    put(r,"applicability",json_pack("{s:s,s:o}","status",status,"reasons",reasons));
}
