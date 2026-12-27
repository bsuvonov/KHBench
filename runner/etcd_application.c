#include "application.h"

static void run(Case *c)
{
    application_run(c,NULL,NULL);
}

static bool cleanup(Case *c)
{
    g_autofree char *name=g_path_get_basename(c->work);
    g_autofree char *group=g_strdup_printf("/sys/fs/cgroup/%s-etcd",name);
    bool removed=rmdir(group)==0 || errno==ENOENT;
    return application_cleanup(c) && removed;
}

static void latency_metrics(Json *sample,const Json *stats,const char *op)
{
    double p50=numeric(stats,"p50_ms"),p99=numeric(stats,"p99_ms");
    require(p50>0 && p99>=p50,"invalid etcd request latency");
    g_autofree char *median=g_strdup_printf("%s_p50_ms",op);
    g_autofree char *tail=g_strdup_printf("%s_p99_ms",op);
    put(sample,median,json_real(p50));
    put(sample,tail,json_real(p99));
}

static Json *report(const Json *events,Count repetitions)
{
    Json *runs=get(events,"etcd_trial");
    require(repetitions>0 && (Count)json_array_size(runs)==repetitions,"incomplete etcd workload");
    Json *geometry=get(json_array_get(runs,0),"geometry");
    require(!strcmp(string(geometry,"operation"),"etcd"),"archive belongs to another operation");
    Count operations=integer(geometry,"operations");
    bool fixed_ordinary=json_object_get(geometry,"ordinary_operations")!=NULL;
    Count planned_ordinary=fixed_ordinary?integer(geometry,"ordinary_operations"):0;
    if (fixed_ordinary)
        require(planned_ordinary>0 && planned_ordinary<operations &&
                planned_ordinary==integer(geometry,"interval_s")*integer(geometry,"rate"),
                "invalid etcd ordinary request plan");
    const char *ops[]={"get","list","update"};
    const char *counters[]={"user_usec","system_usec","minor","major","read_bytes","write_bytes"};
    const char *fault_and_io[]={"minor_faults","major_faults","read_bytes","write_bytes"};
    const char *metrics[]={"total_cpu_ms","user_cpu_ms","system_cpu_ms","minor_faults","major_faults",
        "read_bytes","write_bytes","elapsed_ms","compaction_ms","requests_per_s",
        "get_p50_ms","get_p99_ms","list_p50_ms","list_p99_ms","update_p50_ms","update_p99_ms"};
    Count mix[3]={},ordinary_mix[3]={};
    g_autoptr(Json) samples=json_array();
    size_t i;
    Json *row;
    json_array_foreach(runs,i,row) {
        require(integer(row,"repetition")==1+(Count)i &&
                json_equal(get(row,"geometry"),geometry),"etcd workload parameters changed");
        Json *timed=get(row,"timed"),*ordinary=get(timed,"ordinary"),*stats=get(timed,"stats");
        require(get(timed,"scored")==json_true() && !strcmp(string(timed,"policy"),"native") &&
                integer(timed,"interval_s")==integer(geometry,"interval_s") &&
                integer(timed,"after_s")==integer(geometry,"after_s") &&
                integer(timed,"operations")==operations && integer(timed,"retained_keys")==integer(geometry,"keys") &&
                integer(timed,"compacted_records")==2*integer(geometry,"keys") &&
                get(timed,"obsolete_revision_verified")==json_true(),"incomplete etcd requests or compaction");
        Count requests=0;
        for (size_t j=0;j<G_N_ELEMENTS(ops);j++) {
            Count count=integer(get(stats,ops[j]),"count");
            if (!i) mix[j]=count;
            require(count>0 && count<=operations-requests && count==mix[j],"etcd request mix changed");
            requests+=count;
        }
        require(requests==operations && integer(timed,"read_revisions_verified")==mix[0]+mix[1],
                "missing etcd request verification");
        Json *delta=get(ordinary,"delta"),*total=get(timed,"delta"),*compactions=get(timed,"cp");
        require(json_array_size(compactions)==1,"expected one etcd compaction");
        Json *compact=json_array_get(compactions,0);
        Count elapsed=integer(timed,"end_ns")-integer(timed,"start_ns");
        require(elapsed>0 && integer(compact,"elapsed_ns")>0 && integer(compact,"elapsed_ns")<=elapsed,
                "invalid etcd timing");
        for (size_t j=0;j<G_N_ELEMENTS(counters);j++) {
            Count value=integer(delta,counters[j]);
            require(value>=0 && value<=integer(total,counters[j]),"invalid etcd resource counter");
        }
        double user=integer(delta,"user_usec")/1e3,system=integer(delta,"system_usec")/1e3;
        Json *sample=json_pack("{s:I,s:f,s:f,s:f,s:f,s:f,s:f,s:s}",
            "repetition",(Count)i+1,"total_cpu_ms",user+system,"user_cpu_ms",user,"system_cpu_ms",system,
            "elapsed_ms",elapsed/1e6,"compaction_ms",integer(compact,"elapsed_ns")/1e6,
            "requests_per_s",operations/(elapsed/1e9),"artifact",string(timed,"artifact"));
        for (size_t j=0;j<G_N_ELEMENTS(fault_and_io);j++)
            put(sample,fault_and_io[j],json_incref(get(delta,counters[j+2])));
        Json *ordinary_stats=get(ordinary,"stats"),*ordinary_counts=json_object();
        Count started=0;
        for (size_t j=0;j<G_N_ELEMENTS(ops);j++) {
            Json *op_stats=get(ordinary_stats,ops[j]);
            Count count=integer(op_stats,"count");
            require(count>0 && count<=mix[j],"invalid etcd ordinary request count");
            if (!i) ordinary_mix[j]=count;
            require(!fixed_ordinary || count==ordinary_mix[j],"etcd ordinary request mix changed");
            started+=count;
            put(ordinary_counts,ops[j],json_integer(count));
            latency_metrics(sample,op_stats,ops[j]);
        }
        Json *completed=json_null();
        if (fixed_ordinary) {
            require(started==planned_ordinary && integer(ordinary,"completed")==planned_ordinary,
                    "incomplete etcd pre-compaction work");
            completed=json_integer(planned_ordinary);
        }
        put(sample,"ordinary_request_counts",ordinary_counts);
        put(sample,"ordinary_started",json_integer(started));
        put(sample,"ordinary_completed",completed);
        Json *delay=json_object_get(ordinary,"phase_boundary_delay_ns");
        if (delay) {
            Count ns=integer(ordinary,"phase_boundary_delay_ns");
            require(fixed_ordinary && ns>=0 && ns<=elapsed,"invalid etcd phase boundary delay");
            put(sample,"phase_boundary_delay_ms",json_real(ns/1e6));
        }
        add(samples,sample);
    }
    return json_pack("{s:s,s:s,s:s,s:I,s:o,s:O,s:o}",
        "operation","etcd","version",string(geometry,"version"),"primary_metric","total_cpu_ms",
        "verified_requests_per_trial",operations,
        "planned_pre_compaction_requests_per_trial",fixed_ordinary?json_integer(planned_ordinary):json_null(),
        "individual",samples,
        "statistics",repetition_statistics_with_mean_and_range(samples,metrics,G_N_ELEMENTS(metrics)));
}

static void print(const char *name,const Json *summary)
{
    printf("%s (etcd %s, %zu repetitions)\n",name,string(summary,"version"),
           json_array_size(get(summary,"individual")));
    print_metric_statistics(get(summary,"statistics"));
}

static const Measurement etcd_application={
    .name="etcd_application", .repeatable=true,
    .resolve=application_resolve, .run=run, .cleanup=cleanup, .summarize=report, .print=print,
    .events=(const char *const[]){"etcd_trial",NULL},
    .parameters=(const Parameter[]){{"etcd-interval-s","workloads.application.interval_s"},
        {"etcd-after-s","workloads.application.after_s"},{NULL,NULL}}
};
REGISTER_MEASUREMENT(etcd_application);
