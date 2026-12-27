#include "hb.h"

/* "exclusive" means no persistent second process. Parallel reader lanes
 * can still map the same page within a scan. */
static bool shared(const Json *plan)
{
    if (!json_object_get(plan,"mapping_sharing")) return false;
    const char *mode=string(plan,"mapping_sharing");
    require(!strcmp(mode,"exclusive") || !strcmp(mode,"shared"),
            "mapping_sharing must be exclusive or shared");
    return !strcmp(mode,"shared");
}

bool supports_mapping_sharing(const Measurement *driver,const Json *plan)
{
    if (!strcmp(driver->name,"pte_lock_contention")) {
        Json *readers=json_object_get(json_object_get(plan,"workloads"),"readers");
        if (!g_strcmp0(json_string_value(json_object_get(readers,"generator")),"sqlite_pte_shards"))
            return false;
    }
    for (const Parameter *p=driver->parameters;p && p->flag;p++)
        if (!strcmp(p->flag,"mapping-sharing")) return true;
    return false;
}

/* Saved cases include every field in the workload plan. They omit scale
 * tables, and may predate selector aliases and executable path versioning. */
static bool complete_saved_plan(const Json *plan,const Json *config,bool root)
{
    if (!json_is_object(config)) return false;
    const char *key;
    Json *value;
    json_object_foreach((Json *)plan,key,value) {
        if (root && (!strcmp(key,"scales") || !strcmp(key,"passes_by_scale") ||
                     !strcmp(key,"former_case") || !strcmp(key,"former_anomaly") ||
                     !strcmp(key,"mapping_sharing") || !strcmp(key,"path_order_version")))
            continue;
        Json *saved=json_object_get(config,key);
        if (!saved || (json_is_object(value) && !complete_saved_plan(value,saved,false)))
            return false;
    }
    return true;
}

void default_mapping_sharing(Case *c,const Json *config)
{
    if (!supports_mapping_sharing(c->measurement,c->plan)) return;
    /* Complete saved inputs from before explicit mode pinning ran exclusively.
     * Keep their behavior, while allowing config and CLI overrides normally. */
    bool old_saved=!json_object_get(config,"scales") && !json_object_get(config,"passes_by_scale") &&
        !json_object_get(config,"mapping_sharing") && complete_saved_plan(c->plan,config,true);
    if (old_saved || !json_object_get(c->plan,"mapping_sharing"))
        put(c->plan,"mapping_sharing",json_string(old_saved?"exclusive":"shared"));
}

void resolve_mapping_sharing(Case *c)
{
    if (!json_object_get(c->plan,"mapping_sharing"))
        put(c->plan,"mapping_sharing",json_string(supports_mapping_sharing(c->measurement,c->plan)?"shared":"exclusive"));
    if (shared(c->plan))
        put(c->plan,"mapping_helper",json_pack("{s:s,s:s,s:s}","generator","mmap_workload",
                "mode","hotset --hold","verification","smaps"));
}

static void check_fixture(const Json *ready,Count pages,Count inode,Count checksum)
{
    require(pages>0 && pages<=G_MAXINT64/251 && integer(ready,"inode")==inode &&
            integer(ready,"pages")==pages && integer(ready,"resident")==pages &&
            integer(ready,"checksum")==checksum,"mapping helper fixture mismatch");
}

static Worker start_helper(Case *c,const char *path,Count pages,Count checksum,bool prefix)
{
    if (!shared(c->plan)) return (Worker){0};
    struct stat st;
    if (stat(path,&st)) fail("stat mapping helper fixture: %s",strerror(errno));
    g_autofree char *exe=g_build_filename(c->opt->build,"mmap_workload",NULL);
    require(pages>0 && (!prefix || (c->page>0 && pages<=G_MAXINT64/c->page)),
            "invalid mapping helper size");
    g_autofree char *bytes=prefix?g_strdup_printf("%" JSON_INTEGER_FORMAT,pages*c->page):NULL;
    char *args[]={exe,"hotset",(char *)path,prefix?"--hold-prefix":"--hold",bytes,NULL};
    Worker w=spawn_worker(args);
    Json *ready=event(&w,"ready",240);
    require(integer(ready,"pid")==w.pid,"unexpected mapping helper process");
    check_fixture(ready,pages,st.st_ino,checksum);
    if (prefix) require(integer(ready,"device")== (Count)st.st_dev,"mapping helper device mismatch");
    put(ready,"event",json_string("mapping_helper"));
    emit(c,ready);
    return w;
}

Worker start_mapping_helper(Case *c,const char *path,Count pages)
{
    return start_helper(c,path,pages,page_sum(pages),false);
}

Worker start_mapping_helper_prefix(Case *c,const char *path,Count pages,Count checksum)
{
    return start_helper(c,path,pages,checksum,true);
}

static Count check_snapshot(const Json *snapshot,Count pid,Count bytes)
{
    Count kib=integer(snapshot,"shared_kib");
    require(pid>0 && integer(snapshot,"pid")==pid && integer(snapshot,"rss_kib")==bytes/1024 &&
            kib>=0 && kib<=bytes/1024,"mapping helper lost fixture mappings or changed process");
    return kib;
}

Json *mapping_helper_snapshot(Worker *helper,Count bytes)
{
    if (!helper->pid) return NULL;
    send_command(helper,"snapshot");
    Json *row=event(helper,"held",240);
    json_object_del(row,"event");
    check_snapshot(row,helper->pid,bytes);
    return row;
}

static void check_overlap(const Json *scan,Count shared_kib,const char *rss)
{
    /* smaps counts distinct file pages in the helper. Parallel lanes may
     * overlap, so their union lies between the largest RSS and the sum. */
    Json *lanes=json_object_get(scan,"parallel_readers"), *lane;
    Count minimum=integer(scan,rss);
    if (lanes) {
        size_t i;
        minimum=0;
        json_array_foreach(lanes,i,lane) minimum=MAX(minimum,integer(lane,rss));
    }
    require(shared_kib>=minimum && shared_kib<=integer(scan,rss),
            "mapping helper shared pages disagree with reader RSS");
}

static void check_scan(const Json *scan,const Json *helper,const Json *pte)
{
    Json *before=json_object_get(scan,"helper_before"), *after=json_object_get(scan,"helper_after");
    if (!helper) {
        require(!before && !after,"unexpected mapping helper evidence");
        return;
    }
    Count pages=pte ? integer(pte,"order0_pages") : integer(scan,"file_pages");
    Count page=pte ? 4096 : integer(scan,"base_page_bytes");
    Count pid=integer(helper,"pid");
    require(before && after && page>0 && pages>0 && pages<=G_MAXINT64/page &&
            pid!=integer(pte ? pte : scan,pte ? "pid" : "reader_pid"),"missing or invalid mapping helper evidence");
    check_fixture(helper,pages,integer(pte ? pte : scan,"inode"),page_sum(pages));
    Count start=check_snapshot(before,pid,pages*page), end=check_snapshot(after,pid,pages*page);
    if (pte) {
        /* The contention reader verifies and clears its PTEs before replying. */
        require(!start && !end,"contention reader did not release the fixture");
    } else {
        check_overlap(scan,start,"rss_before_kib");
        check_overlap(scan,end,"rss_kib");
    }
}

static void check_exec_boundaries(const Json *row,const Json *helper,Count bytes)
{
    Json *before=json_object_get(row,"helper_before"),*after=json_object_get(row,"helper_after");
    if (!helper) {
        require(!before && !after,"unexpected executable mapping helper evidence");
        return;
    }
    require(before && after,"missing executable mapping helper boundary");
    Count pid=integer(helper,"pid");
    check_snapshot(before,pid,bytes);
    check_snapshot(after,pid,bytes);
}

static void check_exec_sharing(const Json *events,const Json *helper)
{
    Json *image=json_array_get(json_object_get(events,"exec_image"),0);
    Count bytes=0;
    if (helper) {
        Count pages=integer(image,"loadable_pages");
        require(pages>1 && pages<=G_MAXINT64/4096 &&
                integer(helper,"device")==integer(image,"device"),"invalid executable helper image");
        check_fixture(helper,pages,integer(image,"inode"),integer(image,"loadable_checksum"));
        bytes=pages*4096;
    }
    size_t i,j;
    Json *batch,*profile,*command;
    json_array_foreach(json_object_get(events,"exec_batch"),i,batch)
        check_exec_boundaries(batch,helper,bytes);
    json_array_foreach(json_object_get(events,"exec_profile"),i,profile) {
        check_exec_boundaries(profile,helper,bytes);
        json_array_foreach(get(profile,"commands"),j,command) {
            Json *during=json_object_get(command,"helper_during");
            if (!helper) {
                require(!during,"unexpected executable mapping overlap evidence");
                continue;
            }
            Count pid=integer(helper,"pid"), mapped=1; /* The child also executes its entry stub. */
            require(during && integer(command,"pid")!=pid,"missing executable mapping overlap evidence");
            size_t k;
            Json *mask;
            json_array_foreach(get(command,"present"),k,mask)
                mapped+=__builtin_popcount((unsigned)json_integer_value(mask));
            require(check_snapshot(during,pid,bytes)>=mapped*4,"helper does not share all installed executable pages");
        }
    }
}

void check_mapping_sharing(Json *report,const Json *events)
{
    Json *scans=json_object_get(events,"native_scan"), *pairs=json_object_get(events,"pte_pair"),
         *exec=json_object_get(events,"exec_batch");
    Json *helpers=json_object_get(events,"mapping_helper");
    bool active=shared(events);
    require(active ? (scans || pairs || exec) && json_array_size(helpers)==1 : !helpers,
            "missing or unexpected mapping helper");
    Json *helper=json_array_get(helpers,0), *scan, *pair;
    Json *info=json_array_get(json_object_get(events,"pte_readers"),0);
    size_t i,j;
    json_array_foreach(scans,i,scan) check_scan(scan,helper,NULL);
    json_array_foreach(json_object_get(events,"locality_profile"),i,scan) check_scan(scan,helper,NULL);
    json_array_foreach(pairs,i,pair)
        json_array_foreach(get(pair,"scans"),j,scan) check_scan(scan,helper,info);
    if (exec) check_exec_sharing(events,helper);
    if (json_object_get(events,"mapping_sharing"))
        json_object_set(report,"mapping_sharing",get(events,"mapping_sharing"));
    if (active) {
        Json *summary=json_copy(helper);
        json_object_del(summary,"event");
        put(summary,"verified",json_true());
        put(report,"mapping_helper",summary);
    }
}
