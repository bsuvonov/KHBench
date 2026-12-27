#include "application.h"

/* Keep the prepared tree alive for every warmup and repetition. The case
 * supervisor owns application-home even if make or its driver is killed. */
static void run(Case *c)
{
    Json *plan=get(c->plan,"resolved"), *env=get(plan,"environment");
    g_autofree char *home=g_build_filename(c->work,"application-home","home",NULL);
    put(env,"HOME",json_string(home));
    put(env,"TMPDIR",json_string(home));
    put(env,"GIT_CEILING_DIRECTORIES",json_string(c->work));
    save_plan(c);
    g_autofree char *driver=g_build_filename(c->opt->build,c->measurement->name,NULL);
    g_autofree char *args_json=json_dumps(plan,JSON_COMPACT);
    g_autofree char *count=g_strdup_printf("%u",c->opt->repetitions);
    char *args[]={driver,"run",args_json,c->dir,count,NULL};
    Worker w=spawn_worker(args);
    Count n=integer(plan,"warmups")+c->opt->repetitions;
    for (Count i=0;i<=n;i++) {
        Json *row=event(&w,i ? "make_invocation" : "make_setup",-1);
        retain_until_emit(row);
        if (json_object_get(row,"error")) fail("%s",string(row,"error"));
        emit(c,row);
    }
    finish_worker(&w);
}

static void check_hash(const Json *obj,const char *key)
{
    const char *hash=string(obj,key);
    require(strlen(hash)==64 && strspn(hash,"0123456789abcdef")==64,"invalid application digest");
}

static void check_kernel(const Json *work)
{
    const char *artifacts[]={".config","vmlinux","arch/x86/boot/bzImage"};
    for (size_t i=0;i<G_N_ELEMENTS(artifacts);i++)
        check_hash(get(work,"images"),artifacts[i]);
    const char *sets[]={"sources","objects"};
    for (size_t i=0;i<G_N_ELEMENTS(sets);i++) {
        Json *manifest=get(work,sets[i]);
        require(integer(manifest,"files")>0,"empty kernel file set");
        check_hash(manifest,"sha256");
    }
}

static void check_git(const Json *work)
{
    check_hash(work,"binary_sha256");
    check_hash(work,"outcomes_sha256");
    require(integer(work,"scripts")==999 && !integer(work,"failed") && integer(work,"success")>0,
            "incomplete or failed Git suite");
    Count left=integer(work,"total");
    const char *keys[]={"success","skipped","broken","fixed"};
    for (size_t i=0;i<G_N_ELEMENTS(keys);i++) {
        Count n=integer(work,keys[i]);
        require(n>=0 && n<=left,"inconsistent Git result count");
        left-=n;
    }
    require(!left,"missing Git results");
}

static Json *report(const Json *events,Count repetitions)
{
    Json *setups=get(events,"make_setup"), *runs=get(events,"make_invocation");
    require(json_array_size(setups)==1 && repetitions>0,"missing or duplicate make setup");
    Json *setup=json_array_get(setups,0);
    const char *op=string(setup,"operation");
    bool kernel=!strcmp(op,"kernel_rebuild");
    require(kernel || !strcmp(op,"git_test_suite"),"unknown make operation");
    Count warmups=integer(setup,"warmups");
    require(warmups>=1 && warmups<=G_MAXINT && integer(setup,"jobs")>0 &&
            (Count)json_array_size(runs)==warmups+repetitions,"incomplete make workload");
    Json *reference=kernel ? get(setup,"initial") : get(json_array_get(runs,0),"work");
    if (kernel) check_kernel(reference);
    else check_git(reference);
    static const char *const metrics[]={"elapsed_ms","user_ms","system_ms","total_cpu_ms",
        "minor_faults","major_faults","block_input","block_output","voluntary_ctx","involuntary_ctx"};
    g_autoptr(Json) samples=json_array();
    size_t i;
    Json *row;
    json_array_foreach(runs,i,row) {
        bool warm=(Count)i<warmups;
        Count index=(Count)i+1-(warm ? 0 : warmups);
        require(get(row,"warmup")==json_boolean(warm) && integer(row,"index")==index &&
                !json_object_get(row,"error") && !integer(row,"returncode"),"invalid make invocation");
        require(json_equal(get(row,"work"),reference),"make workload changed between runs");
        Count elapsed=integer(row,"elapsed_ns"), user=integer(row,"user_us"), sys=integer(row,"system_us");
        require(elapsed>0 && user>=0 && sys>=0,"invalid make timing");
        if (warm) continue;
        Json *sample=json_pack("{s:I,s:s,s:f,s:f,s:f,s:f}","repetition",index,"log",string(row,"log"),
            "elapsed_ms",elapsed/1e6,"user_ms",user/1e3,"system_ms",sys/1e3,"total_cpu_ms",user/1e3+sys/1e3);
        for (size_t j=4;j<G_N_ELEMENTS(metrics);j++) {
            require(integer(row,metrics[j])>=0,"negative make resource counter");
            json_object_set(sample,metrics[j],get(row,metrics[j]));
        }
        add(samples,sample);
    }
    return json_pack("{s:s,s:s,s:I,s:I,s:O,s:s,s:O,s:o}","operation",op,"revision",string(setup,"revision"),
        "jobs",integer(setup,"jobs"),"warmups",warmups,"verified_work",reference,
        "primary_metric","elapsed_ms","individual",samples,
        "statistics",repetition_statistics_with_mean_and_range(samples,metrics,G_N_ELEMENTS(metrics)));
}

static void print(const char *name,const Json *summary)
{
    printf("%s (-j%"JSON_INTEGER_FORMAT", %"JSON_INTEGER_FORMAT" warmups)\n",
           name,integer(summary,"jobs"),integer(summary,"warmups"));
    Json *sample;
    size_t i;
    json_array_foreach(get(summary,"individual"),i,sample)
        printf("  %zu  %.3f ms elapsed, %.3f ms CPU, %"JSON_INTEGER_FORMAT" minor faults\n",
               i+1,numeric(sample,"elapsed_ms"),numeric(sample,"total_cpu_ms"),integer(sample,"minor_faults"));
    print_metric_statistics(get(summary,"statistics"));
}

static const Measurement make_application={
    .name="make_application", .repeatable=true,
    .resolve=application_resolve, .run=run, .cleanup=application_cleanup, .summarize=report, .print=print,
    .events=(const char *const[]){"make_setup","make_invocation",NULL},
    .parameters=(const Parameter[]){{"jobs","workloads.application.jobs"},
        {"warmups","workloads.application.warmups"},{"source-repo","workloads.application.source_repo"},{NULL,NULL}}
};
REGISTER_MEASUREMENT(make_application);
