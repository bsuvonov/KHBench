#include "hb.h"
#include <math.h>

/* Zero selects the configured per-scale reference schedule. */
int workload_mode_passes(const char *mode)
{
    if (!strcmp(mode,"quick")) return 4;
    if (!strcmp(mode,"standard")) return 16;
    if (!strcmp(mode,"extended")) return 0;
    return -1;
}

Count profile_passes(const Json *profiles,const char *scale)
{
    if (!profiles) return 1;
    require(json_is_object(profiles) && json_object_size(profiles)==G_N_ELEMENTS(case_scales),
            "passes_by_scale needs small, medium and large");
    for (size_t i=0;i<G_N_ELEMENTS(case_scales);i++) {
        Count n=integer(profiles,case_scales[i]);
        require(n>=1 && n<=G_MAXINT,"invalid passes_by_scale");
    }
    return scale ? integer(profiles,scale) : 1;
}

/* Preserve the timing boundaries of each original scan or search. */
static Count duration(const Json *row)
{
    if (!strcmp(string(row,"event"),"ldap_search")) {
        double ns=numeric(row,"seconds")*1e9;
        require(ns>=1 && ns<G_MAXINT64/2,"invalid search duration");
        return llround(ns);
    }
    Count ns=integer(row,"elapsed_ns");
    require(ns>0 && ns<G_MAXINT64/2,"invalid scan duration");
    return ns;
}

/* Pass zero preserves the original sequence. Restart at the same seed
 * for every repetition. Randomized layouts need a nonzero 32-bit seed. */
Count pass_seed(Count seed,Count index)
{
    if (!index) return seed;
    return 1+(((guint64)seed+index*UINT64_C(2654435761))%UINT32_MAX);
}

bool scan_pending(const Case *c,unsigned done)
{
    if (!c->opt->min_timed_ms) return done<c->opt->repetitions*MAX(c->passes,1u);
    if (c->completed_batches>=c->opt->repetitions) return false;
    require(done<G_MAXINT,"too many timing scans");
    return true;
}

void account_scan(Case *c,const Json *row)
{
    if (!c->opt->min_timed_ms) return;
    c->timed_ns+=duration(row);
    if (c->timed_ns>=c->opt->min_timed_ms*1000000LL) {
        c->timed_ns=0;
        c->completed_batches++;
    }
}

/* Group complete scans by the declared count. Only legacy duration diagnostics
 * consult elapsed time to decide where a measurement ends. */
Json *timed_batches(const Json *events,Count repetitions,Count ms,Count *scans)
{
    Json *rows=json_object_get(events,"native_scan");
    bool ldap=json_object_get(events,"ldap_search")!=NULL;
    Count pages=0, passes=json_integer_value(json_object_get(events,"passes"));
    if (ldap) rows=get(events,"ldap_search");
    else if (!rows) {
        rows=get(events,"cache_scan");
        pages=integer(json_array_get(get(events,"cache_reader"),0),"pages");
    }
    *scans=json_array_size(rows);
    require(*scans>=repetitions && *scans<=G_MAXINT,"invalid scan count");
    if (passes) require(*scans==passes*repetitions,"wrong number of fixed-work scans");
    bool parallel=json_object_get(json_array_get(rows,0),"parallel_readers")!=NULL;
    Count elapsed=0, count=0, work=0;
    double cpu=0;
    Json *result=json_array(),*s;
    size_t i;
    json_array_foreach(rows,i,s) {
        require(integer(s,"repetition")==1+(Count)i,"unexpected scan order");
        Count ns=duration(s);
        require(ns<=G_MAXINT64-elapsed,"measurement duration overflow");
        elapsed+=ns;
        count++;
        if (!ldap) {
            Count reads=pages ? pages : integer(s,"reads");
            require(reads>0 && reads<=G_MAXINT64-work,"invalid timed work");
            work+=reads;
            cpu+=integer(s,"cpu_ns");
        }
        if (passes ? count<passes : elapsed<ms*1000000LL) continue;
        Json *r=json_pack("{s:I,s:I,s:I}","measurement",(Count)json_array_size(result)+1,
                          "scans",count,"elapsed_ns",elapsed);
        if (ldap) put(r,"search_ms",json_real(elapsed/1e6/count));
        else {
            put(r,"touches",json_integer(work));
            if (parallel) put(r,"touches_per_second",json_real(1e9*work/elapsed));
            put(r,"cpu_ns_per_touch",json_real(cpu/work));
            put(r,"elapsed_ns_per_touch",json_real((double)elapsed/work));
        }
        add(result,r);
        count=elapsed=work=0;
        cpu=0;
    }
    require(!count && (Count)json_array_size(result)==repetitions,"incomplete timed measurements");
    const char *metrics[]={ldap?"search_ms":"cpu_ns_per_touch","elapsed_ns_per_touch","touches_per_second"};
    Json *stats=repetition_statistics(result,metrics,ldap ? 1 : parallel ? 3 : 2);
    return json_pack("{s:I,s:o,s:o}",passes?"passes":"min_timed_ms",passes?passes:ms,"individual",result,"statistics",stats);
}

void print_batches(const char *name,const Json *batches)
{
    Json *rows=get(batches,"individual"), *r;
    if (json_object_get(batches,"passes"))
        printf("%s (%zu measurements, %"JSON_INTEGER_FORMAT" passes each)\n",
               name,json_array_size(rows),integer(batches,"passes"));
    else printf("%s (%zu measurements, minimum %"JSON_INTEGER_FORMAT" ms each)\n",
           name,json_array_size(rows),integer(batches,"min_timed_ms"));
    size_t i;
    json_array_foreach(rows,i,r) {
        printf("  %zu  %"JSON_INTEGER_FORMAT" scans, %.3f ms total, ",i+1,
               integer(r,"scans"),integer(r,"elapsed_ns")/1e6);
        if (json_object_get(r,"search_ms")) printf("%.3f ms/search\n",numeric(r,"search_ms"));
        else printf("%.2f CPU ns/touch\n",numeric(r,"cpu_ns_per_touch"));
    }
    print_metric_statistics(get(batches,"statistics"));
}
