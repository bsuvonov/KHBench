#include "application.h"
#include <sys/wait.h>

static Json *invoke(char **args,const char *cwd,Json *runtime)
{
    g_auto(GStrv) env=NULL;
    if (runtime) {
        const char *key;
        Json *value;
        json_object_foreach((Json *)runtime,key,value)
            env=g_environ_setenv(env,key,json_string_value(value),TRUE);
    } else {
        /* Only source preparation needs the caller's toolchain and network configuration. */
        env=g_get_environ();
        const char *const clear[]={"GIT_DIR","GIT_WORK_TREE","GIT_OBJECT_DIRECTORY","GIT_ALTERNATE_OBJECT_DIRECTORIES",
                                   "GIT_CONFIG_COUNT","GIT_CONFIG_PARAMETERS","PYTHONHOME","PYTHONPATH"};
        for (size_t i=0;i<G_N_ELEMENTS(clear);i++) env=g_environ_unsetenv(env,clear[i]);
        g_auto(GStrv) keys=g_listenv();
        for (char **key=keys;*key;key++)
            if (g_str_has_prefix(*key,"GIT_TRACE")) env=g_environ_unsetenv(env,*key);
    }
    g_autofree char *output=NULL;
    g_autoptr(GError) error=NULL;
    int rc;
    if (!g_spawn_sync(cwd,args,env,G_SPAWN_SEARCH_PATH_FROM_ENVP,NULL,NULL,&output,NULL,&rc,&error)) fail("%s",error->message);
    require(WIFEXITED(rc) && WEXITSTATUS(rc)==0,"application driver failed");
    Json *row=json_loads(output,JSON_REJECT_DUPLICATES,NULL);
    require(json_is_object(row),"invalid response from application");
    return row;
}

void application_resolve(Case *c,Json *host)
{
    Json *input=get(get(c->plan,"workloads"),"application");
    require(!strcmp(string(input,"generator"),c->measurement->name),"generator must match the selected application case");
    g_autoptr(Json) p=json_deep_copy(input);
    c->page=integer(host,"base_page_bytes");
    put(c->plan,"host",json_incref(host));
    put(p,"page",json_integer(c->page));
    Json *budget=json_object_get(json_object_get(c->plan,"resources"),"file_corpus_budget");
    if (budget) {
        Count min=capacity(string(budget,"min")),max=capacity(string(budget,"max"));
        require(min>0 && min<=max && max<=((Count)1<<40),"invalid file corpus budget");
        Count bytes=MIN(max,fraction(integer(host,"effective_ram_bytes"),budget,"fraction_of_ram",c->page));
        put(p,"fixture_budget_bytes",json_integer(bytes));
        if (bytes<min) {
            put(c->plan,"resolved",json_incref(p));
            applicability(c,"unsupported","resolved budget cannot hold the minimum file corpus");
            return;
        }
    }
    put(p,"cpus",json_incref(get(host,"preferred_cpus")));
    put(p,"build_directory",json_string(c->opt->build));
    put(p,"build_sources",json_boolean(!c->opt->preview));
    g_autofree char *driver=g_build_filename(c->opt->build,c->measurement->name,NULL);
    if (access(driver,X_OK) && c->opt->preview) {
        g_free(driver);
        driver=g_build_filename(c->opt->root,"build",c->measurement->name,NULL);
    }
    if (access(driver,X_OK)) {
        put(c->plan,"resolved",json_incref(p));
        applicability(c,"unsupported","case executable build pending; run make");
        return;
    }
    g_autofree char *apps=g_build_filename(c->opt->root,"workloads","applications",NULL);
    g_autofree char *settings=json_dumps(p,JSON_COMPACT);
    char *args[]={driver,"describe",settings,apps,NULL};
    Json *plan=invoke(args,NULL,NULL);
    if (json_object_get(c->plan,"minimum_events"))
        put(plan,"minimum_events",json_integer(minimum_events(c->plan,3)));
    if (json_object_get(c->plan,"minimum_event_percent"))
        put(plan,"minimum_event_percent",json_integer(minimum_event_percent(c->plan)));
    put(c->plan,"resolved",plan);
    const char *why=json_string_value(json_object_get(plan,"unavailable"));
    if (!why) {
        Json *scratch=get(host,"scratch");
        bool ramdisk=json_object_get(plan,"ramdisk_bytes")!=NULL;
        bool cold=!json_is_false(json_object_get(plan,"requires_block_scratch"));
        if (cold && !ramdisk && !json_array_size(get(scratch,"devices"))) why="cold input requires block-backed scratch";
        else if (integer(plan,"scratch_bytes")+(16<<20)>integer(scratch,"free_bytes")) why="insufficient scratch space for application inputs";
        else if (integer(plan,"memory_bytes")>integer(host,"warm_cache_capacity_bytes")) why="insufficient memory for the application fixture";
    }
    applicability(c,why?"unsupported":"eligible",why);
}

bool application_remove_workdir(Case *c, const char *name)
{
    g_autofree char *path=g_build_filename(c->work,name,NULL);
    return rmdir(path)==0 || errno==ENOENT;
}

bool application_cleanup(Case *c)
{
    /* Libraries can create nested configuration directories in the case-owned home. */
    g_autofree char *home=g_build_filename(c->work,"application-home",NULL);
    char *args[]={"/bin/rm","-rf","--",home,NULL};
    int status;
    return g_spawn_sync(NULL,args,NULL,0,NULL,NULL,NULL,NULL,&status,NULL) && status==0;
}

void application_run(Case *c, const char *observer_binary, const char *observer_object)
{
    Json *plan=get(c->plan,"resolved");
    Json *env=get(plan,"environment");
    g_autofree char *home=g_build_filename(c->work,"application-home",NULL);
    put(env,"HOME",json_string(home));
    put(env,"TMPDIR",json_string(home));
    put(plan,"launch_resource_limits",process_resource_limits());
    save_plan(c);
    g_autofree char *file=g_build_filename(c->work,"application.json",NULL);
    g_autofree char *driver=g_build_filename(c->opt->build,c->measurement->name,NULL);
    g_autofree char *observer=observer_binary ? g_build_filename(c->opt->build,observer_binary,NULL) : NULL;
    g_autofree char *obj=observer_object ? g_build_filename(c->opt->build,observer_object,NULL) : NULL;
    for (unsigned i=1;i<=c->opt->repetitions;i++) {
        g_autoptr(Json) trial=json_copy(plan);
        put(trial,"repetition",json_integer(i));
        save_json(file,trial);
        g_autofree char *ev=g_strdup_printf("%s/observation-%u.json",c->dir,i);
        g_autoptr(Json) row=json_pack("{s:s,s:i,s:O}","event",c->measurement->events[0],"repetition",i,"geometry",plan);
        for (unsigned pass=0;pass<2;pass++) {
            if (pass && (!observer || !obj || access(observer,X_OK) || access(obj,R_OK))) {
                put(row,"replay",json_pack("{s:{s:s,s:s}}","evidence","status","unavailable","reason","observer executable or BPF object unavailable"));
                break;
            }
            char *args[]={driver,pass?"replay":"timed",file,observer?observer:"",obj?obj:"",ev,NULL};
            if (mkdir(home,0700)) fail("create private application home: %s",strerror(errno));
            put(row,pass?"replay":"timed",invoke(args,c->work,env));
            require(application_cleanup(c),"remove private application home after pass");
        }
        emit(c,json_incref(row));
    }
}
