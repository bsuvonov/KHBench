#include "hb.h"
#include "order_fingerprint.h"

/* The page-type counters cover both global and memory-cgroup LRU reclaim. */
static const char *const reclaim_keys[] = {"pgscan_anon","pgscan_file","pgsteal_anon","pgsteal_file"};
static const char *window_comparison_status(const Json *scan);

static Json *mapping_snapshot(bool track_major)
{
    g_autofree char *text = read_optional("/proc/vmstat");
    if (!text) return json_null();
    g_autoptr(Json) vm = parse_counters(text);
    Json *snapshot = json_object();
    for (size_t i=0; i<G_N_ELEMENTS(reclaim_keys); i++) {
        const char *key = reclaim_keys[i];
        Json *value = json_object_get(vm,key);
        json_object_set(snapshot,key,value ? value : json_null());
    }
    if (track_major) {
        Json *value=json_object_get(vm,"pgmajfault");
        json_object_set(snapshot,"pgmajfault",value ? value : json_null());
    }
    return snapshot;
}

Json *mapping_reclaim_snapshot(void)
{
    return mapping_snapshot(false);
}

static void check_reader_isolation(const Json *scan,bool parallel);

/* All threads execute the same trace. Keep geometry and coverage per
 * mapping, but score total work divided by the wall span of the group. */
static Count reader_count(const Json *scan)
{
    return json_object_get(scan,"reader_cpus") ? (Count)json_array_size(get(scan,"reader_cpus")) : 1;
}

static Json *parallel_totals(const Json *scan)
{
    Json *cpus=get(scan,"reader_cpus"), *rows=get(scan,"parallel_readers");
    Json *obs=get(scan,"folio_observation"), *folios=get(obs,"readers");
    size_t n=json_array_size(cpus);
    require(n>=2 && n<G_MAXINT && n==json_array_size(rows) && n==json_array_size(folios),
            "incomplete parallel mapping scan");
    const char *keys[]={"reads","checksum","rss_before_kib","rss_kib","minor_faults","major_faults",
                        "input_blocks","cpu_ns"};
    Count totals[G_N_ELEMENTS(keys)]={0}, first=G_MAXINT64,last=0,earliest=G_MAXINT64,latest=0;
    bool excluded=false,unverified=false;
    Count reads=integer(scan,"reads_per_reader"), checksum=integer(scan,"checksum_per_reader");
    require(reads>0 && checksum>0,"missing per-reader trace");
    for (size_t i=0;i<n;i++) {
        Json *row=json_array_get(rows,i);
        Count cpu=integer(row,"cpu"), start=integer(row,"start_ns"), end=integer(row,"end_ns");
        require(cpu>=0 && cpu<G_MAXINT && json_equal(get(row,"cpu"),json_array_get(cpus,i)) &&
                start>0 && end>start && integer(row,"cpu_ns")>0,"invalid reader CPU or timing");
        first=MIN(first,start);
        last=MAX(last,start);
        earliest=MIN(earliest,end);
        latest=MAX(latest,end);
        g_autoptr(Json) lane=json_copy((Json *)scan);
        json_object_del(lane,"reader_cpus");
        json_object_del(lane,"parallel_readers");
        put(lane,"expected_reads",json_integer(reads));
        put(lane,"expected_checksum",json_integer(checksum));
        for (size_t k=0;k<G_N_ELEMENTS(keys);k++) {
            Count v=integer(row,keys[k]);
            require(v>=0 && v<=G_MAXINT64-totals[k],"invalid parallel reader counter");
            totals[k]+=v;
            json_object_set(lane,keys[k],get(row,keys[k]));
        }
        require(json_is_object(json_array_get(folios,i)),"invalid reader folio evidence");
        g_autoptr(Json) f=json_copy(json_array_get(folios,i));
        json_object_set(f,"host_vmstat_after",get(obs,"host_vmstat_after"));
        json_object_set(lane,"folio_observation",f);
        check_reader_isolation(lane,true);
        const char *status=window_comparison_status(lane);
        excluded |= !strcmp(status,"excluded_large_folios");
        unverified |= !strcmp(status,"unverified");
    }
    g_autoptr(Json) result=json_pack("{s:I,s:I,s:I,s:s,s:n}",
        "elapsed_ns",latest-first,"start_skew_ns",last-first,"common_ns",MAX((Count)0,earliest-last),
        "parallel_window_status",excluded ? "excluded_large_folios" : unverified ? "unverified" : "eligible_order_0",
        "cycles");
    for (size_t k=0;k<G_N_ELEMENTS(keys);k++) put(result,keys[k],json_integer(totals[k]));
    json_object_set(result,"expected_reads",get(result,"reads"));
    json_object_set(result,"expected_checksum",get(result,"checksum"));
    return g_steal_pointer(&result);
}

static void check_mapping_isolation(const Json *scan)
{
    if (json_object_get(scan,"parallel_readers") || json_object_get(scan,"reader_cpus")) {
        g_autoptr(Json) totals=parallel_totals(scan);
        const char *key;
        Json *v;
        json_object_foreach(totals,key,v)
            require(json_equal(v,get(scan,key)),"parallel mapping summary disagrees with reader evidence");
        return;
    }
    check_reader_isolation(scan,false);
}

static void check_reader_isolation(const Json *scan,bool parallel)
{
    Count pages = integer(scan,"file_pages"), page_bytes = integer(scan,"base_page_bytes");
    Count reads = integer(scan,"reads");
    require(pages>0 && reads>0 && reads<=pages && page_bytes>=1024 && page_bytes%1024==0,
            "invalid native scan page counts");
    if (json_object_get(scan,"expected_reads") || json_object_get(scan,"expected_checksum"))
        require(reads==integer(scan,"expected_reads") && integer(scan,"checksum")==integer(scan,"expected_checksum"),
                "sparse read count or checksum mismatch");
    require(integer(scan,"resident_before")==pages && integer(scan,"resident_after")==pages &&
            !json_object_get(scan,"residency_loss"),
            "sparse file must be fully cached before and after the scan");
    Json *partial=json_object_get(scan,"partial_windows");
    if (partial) check_partial_windows(scan,partial);
    else require(integer(scan,"rss_before_kib")==0,"file mapping already had resident entries before the scan");
    require(integer(scan,"input_blocks")==0,"reader incurred block input during the scan");
    Count major=integer(scan,"major_faults");
    if (major) {
        /* mm_account_fault() charges a retried fault to ru_majflt even
         * without VM_FAULT_MAJOR. A filemap cache miss also increments
         * PGMAJFAULT. Require the same independent evidence on every
         * warm parallel scan, regardless of the fraction touched. */
        require(major>0 && parallel,
                "reader incurred major faults during the scan");
        Json *start=json_object_get(get(scan,"host_vmstat_before"),"pgmajfault");
        Json *end=json_object_get(get(scan,"host_vmstat_after"),"pgmajfault");
        require(json_is_integer(start) && json_integer_value(start)>=0 && json_equal(start,end),
                "reader incurred major faults without a verified unchanged host pgmajfault counter");
    }
    require(integer(scan,"minor_faults")>0,"fresh file mapping produced no minor faults");

    Count rss = integer(scan,"rss_kib"), page_kib = page_bytes/1024;
    require(rss>=0 && rss%page_kib==0 && rss/page_kib>=reads && rss/page_kib<=pages,
            "final mapping RSS is inconsistent with the touched pages or file size");

    Json *before = get(scan,"host_vmstat_before"), *after = get(scan,"host_vmstat_after");
    for (size_t i=0; i<G_N_ELEMENTS(reclaim_keys); i++) {
        const char *key = reclaim_keys[i];
        Json *start = json_object_get(before,key), *end = json_object_get(after,key);
        if (!json_is_integer(start) || !json_is_integer(end) ||
            json_integer_value(start)<0 || json_integer_value(end)<0)
            fail("cannot verify zero reclaim: missing or invalid /proc/vmstat counter %s",key);
        if (!json_equal(start,end))
            fail("zero-reclaim check failed: host %s changed from %" JSON_INTEGER_FORMAT " to %" JSON_INTEGER_FORMAT,
                 key,json_integer_value(start),json_integer_value(end));
    }
    if (json_is_true(json_object_get(scan,"require_order_0"))) {
        const char *status=window_comparison_status(scan);
        if (strcmp(status,"eligible_order_0")) fail("mapping requires order-0 folios: %s",status);
    }
    Json *job=partial ? get(get(scan,"partial_windows"),"job") : NULL;
    if (job && json_object_get(job,"folio_order")) {
        Count order=integer(job,"folio_order"), pages=integer(scan,"file_pages");
        Json *obs=get(scan,"folio_observation");
        require(order>=0 && order<=6 && !strcmp(string(job,"generator"),"mmap_workload") &&
                integer(obs,"verified_order")==order &&
                integer(obs,"verified_pages")==pages && integer(obs,"page_flags_errno")==0 &&
                integer(obs,"present")==pages && integer(obs,"compound_pages")== (order ? pages : 0),
                "missing or inconsistent folio-order evidence");
    }
}

static Json *window_coverage(Worker *w, Count width)
{
    send_command(w,"coverage %" JSON_INTEGER_FORMAT,width);
    Json *result=event(w,"coverage",240);
    require(integer(result,"window_pages")==width,"worker reported a different coverage window");
    json_object_del(result,"event");
    return result;
}

/* A new pass can replace the page list. Verify that we are classifying
 * the same sequence of indices the worker used. */
static bool mark_listed_pages(const Case *c, const Json *row, char *vec, Count pages)
{
    g_autofree char *path=g_build_filename(c->work,"page-list",NULL);
    g_autoptr(GMappedFile) file=g_mapped_file_new(path,FALSE,NULL);
    gsize bytes=file ? g_mapped_file_get_length(file) : 0;
    if (!bytes || bytes%sizeof(uint64_t)) return false;
    const uint64_t *order=(const uint64_t *)g_mapped_file_get_contents(file);
    uint64_t hash=ORDER_FINGERPRINT_INITIAL;
    for (gsize i=0;i<bytes/sizeof(*order);i++) {
        if (order[i]>=(uint64_t)pages) return false;
        vec[order[i]]|=2;
        hash=order_fingerprint_add(hash,order[i]);
    }
    char fingerprint[17];
    snprintf(fingerprint,sizeof(fingerprint),"%016" PRIx64,hash);
    return !g_strcmp0(fingerprint,json_string_value(json_object_get(row,"order_fingerprint")));
}

/* The worker saved the exact failed mincore sample. All parallel readers
 * share a file and a demand set. A NULL geometry denotes an explicit list. */
static void describe_loss(const Case *c, Json *loss, const Json *row, const Json *geometry,
                          Count pages, Count missing)
{
    enum { inline_limit = 64 };
    /* A leftover vector can have the right length and resident count. */
    if (!json_is_true(json_object_get(row,"residency_map_saved"))) {
        put(loss,"detail_error",json_string("worker did not confirm saving this mincore vector"));
        return;
    }
    g_autofree char *path=g_build_filename(c->work,"residency-map",NULL);
    g_autofree char *vec=NULL;
    gsize len;
    if (!g_file_get_contents(path,&vec,&len,NULL) || len!=(gsize)pages) {
        put(loss,"detail_error",json_string("missing or incomplete mincore vector"));
        return;
    }
    Count counted=0;
    for (Count i=0;i<pages;i++) {
        vec[i]&=1; /* Only bit zero is defined by mincore. */
        counted+=vec[i];
    }
    if (counted!=pages-missing) {
        put(loss,"detail_error",json_string("mincore vector disagrees with resident count"));
        return;
    }
    /* Use bit one for demand, independently of PTE presence. */
    if (geometry) {
        Count stride=integer(geometry,"stride_pages"), offset=integer(geometry,"target_offset_pages");
        Count width=integer(geometry,"pages_per_region");
        for (Count i=offset;i<pages;i+=stride)
            for (Count j=0;j<width;j++) vec[i+j]|=2;
    } else if (!mark_listed_pages(c,row,vec,pages)) {
        put(loss,"detail_error",json_string("missing or mismatched demand trace"));
        return;
    }

    Json *sample=json_array();
    put(loss,"pages",sample);
    g_autofree char *out=NULL;
    FILE *csv=NULL;
    if (missing>inline_limit) {
        out=g_build_filename(c->dir,"missing-pages.csv",NULL);
        csv=fopen(out,"wx");
        if (csv) fputs("page_index,demanded\n",csv);
    }
    Count demanded=0;
    for (Count i=0;i<pages;i++) {
        if (vec[i]&1) continue;
        bool touched=vec[i]&2;
        demanded+=touched;
        if (json_array_size(sample)<inline_limit)
            add(sample,json_pack("{s:I,s:b}","page_index",i,"demanded",touched));
        if (csv) fprintf(csv,"%" JSON_INTEGER_FORMAT ",%d\n",i,touched);
    }
    put(loss,"missing_demanded_pages",json_integer(demanded));
    put(loss,"missing_undemanded_pages",json_integer(missing-demanded));
    if (csv) {
        bool failed=ferror(csv);
        if (fclose(csv) || failed) unlink(out);
        else put(loss,"all_pages_csv",json_string("missing-pages.csv"));
    }
    if (out && !json_object_get(loss,"all_pages_csv"))
        put(loss,"detail_error",json_string("could not archive full missing page list"));
}

static void reject_residency(const Case *c, Json *row, const Json *geometry,
                             Count pages, Count resident, unsigned scan, const char *phase)
{
    if (!json_object_get(row,"resident_after")) {
        put(row,"event",json_string("residency_failure"));
        put(row,"repetition",json_integer(scan));
        put(row,"base_page_bytes",json_integer(c->page));
        put(row,"pages",json_integer(pages));
    }
    retain_until_emit(row);
    Count missing=pages-resident;
    Json *loss=json_pack("{s:s,s:I}","phase",phase,"missing_pages",missing);
    if (c->passes) put(loss,"pass_number",json_integer(1+(scan-1)%c->passes));
    put(row,"residency_loss",loss);
    describe_loss(c,loss,row,geometry,pages,missing);
    if (json_object_get(loss,"missing_demanded_pages"))
        fail("sparse file must be fully cached (scan %u, %s): %" JSON_INTEGER_FORMAT
             " pages missing, %" JSON_INTEGER_FORMAT " demanded, %" JSON_INTEGER_FORMAT " undemanded",
             scan,phase,missing,integer(loss,"missing_demanded_pages"),integer(loss,"missing_undemanded_pages"));
    fail("sparse file must be fully cached (scan %u, %s): %" JSON_INTEGER_FORMAT " pages missing (%s)",
         scan,phase,missing,string(loss,"detail_error"));
}

static void mapping_scan(Case *c, const Json *job, Worker w, Count pages, unsigned repetition,
                         Json *indexed,Worker *helper,bool profile)
{
    g_autoptr(Json) ready = event(&w,"ready",240);
    Count resident_before = integer(ready,"resident");
    Json *partial=json_object_get(job,"pte_layout") ? indexed : NULL;
    const Json *geometry=indexed && !partial ? NULL : job;
    if (integer(ready,"pages")==pages && resident_before>=0 && resident_before<pages)
        reject_residency(c,ready,geometry,pages,resident_before,repetition,"before_scan");
    if (integer(ready,"pages")!=pages || resident_before!=pages)
        fail("expected %" JSON_INTEGER_FORMAT " cached file pages before timing, found %" JSON_INTEGER_FORMAT
             " resident of %" JSON_INTEGER_FORMAT,pages,resident_before,integer(ready,"pages"));
    if (partial) {
        send_command(&w,"prepare");
        g_autoptr(Json) prepared=event(&w,"prepared",240);
        Count resident=integer(prepared,"resident");
        if (resident>=0 && resident<pages)
            reject_residency(c,prepared,geometry,pages,resident,repetition,"after_prepare");
        require(resident==pages && integer(prepared,"verified_pte_pages")==pages,"initial page table did not match mask");
    }
    Json *cpus=json_object_get(job,"reader_cpus");
    bool track_major=cpus!=NULL;
    g_autoptr(Json) held=mapping_helper_snapshot(helper,pages*c->page);
    Json *before = mapping_snapshot(track_major);
    send_command(&w,profile ? "profile-regions" : "scan");
    g_autoptr(Json) scan=event(&w,"scan",240);
    put(scan,"host_vmstat_before",before);
    put(scan,"host_vmstat_after",mapping_snapshot(track_major));
    if (held) {
        put(scan,"helper_before",g_steal_pointer(&held));
        put(scan,"helper_after",mapping_helper_snapshot(helper,pages*c->page));
    }
    if (partial) {
        json_object_set(scan,"partial_windows",partial);
        json_object_set(scan,"base_page_phase",get(ready,"base_page_phase"));
        put(scan,"expected_reads",json_integer(pages));
        json_object_set(scan,"expected_checksum",get(get(partial,"population"),"expected_checksum"));
    } else if (indexed && json_object_get(job,"page_order")) {
        json_object_set(scan,"placement_demand",indexed);
        json_object_set(scan,"expected_reads",get(indexed,"expected_reads"));
        json_object_set(scan,"expected_checksum",get(indexed,"expected_checksum"));
    } else if (json_object_get(job,"tile_pattern")) {
        json_object_set(scan,"tile_column",indexed);
        json_object_set(scan,"base_page_phase",get(ready,"base_page_phase"));
        json_object_set(scan,"expected_reads",get(indexed,"expected_reads"));
        json_object_set(scan,"expected_checksum",get(indexed,"expected_checksum"));
    } else if (indexed) {
        Json *demand=get(indexed,"demand");
        const char *kind=json_object_get(job,"locality_schedule") ? "sparse_dense" :
                         json_object_get(job,"dense_pattern") ? "dense_coverage" : "sparse_windows";
        json_object_set(scan,kind,indexed);
        json_object_set(scan,"base_page_phase",get(ready,"base_page_phase"));
        json_object_set(scan,"expected_reads",get(demand,"expected_reads"));
        json_object_set(scan,"expected_checksum",get(demand,"expected_checksum"));
    } else {
        Count reads = pages/integer(job,"stride_pages")*integer(job,"pages_per_region");
        put(scan,"expected_reads",json_integer(reads));
        put(scan,"expected_checksum",json_integer(fixture_checksum(job,pages)));
    }
    if (json_object_get(job,"page_order")) {
        require(integer(ready,"base_page_phase")==0,"placement reader returned an unaligned mapping");
        Json *shape=json_object();
        const char *keys[]={"generator","stride_pages","target_offset_pages","pages_per_region","page_order","seed"};
        for (size_t i=0;i<G_N_ELEMENTS(keys);i++) json_object_set(shape,keys[i],get(job,keys[i]));
        if (json_object_get(job,"placement_version"))
            json_object_set(shape,"placement_version",get(job,"placement_version"));
        json_object_set(shape,"base_page_phase",get(ready,"base_page_phase"));
        json_object_set(shape,"window_pages",get(get(c->plan,"mapping"),"placement_window_pages"));
        json_object_set(shape,"native_window_pages",get(c->plan,"native_window_pages"));
        put(scan,"placement",shape);
    }
    if (json_is_true(json_object_get(get(c->plan,"mapping"),"tile_column")) && !json_object_get(scan,"tile_column"))
        put(scan,"tile_column",json_pack("{s:I,s:I,s:I,s:s}","row_pages",integer(job,"stride_pages"),
            "tile_pages",integer(job,"pages_per_region"),"offset_pages",integer(job,"target_offset_pages"),
            "reader",string(job,"generator")));
    Json *strict=json_object_get(get(c->plan,"mapping"),"require_order_0");
    if (strict) json_object_set(scan,"require_order_0",strict);
    put(scan,"event",json_string(profile ? "locality_profile" : c->measurement->events[0]));
    put(scan,"repetition",json_integer(profile ? 0 : repetition));
    if (profile) put(scan,"diagnostic_index",json_integer(repetition));
    json_object_set(scan,"reader_pid",get(ready,"pid"));
    json_object_set(scan,"inode",get(ready,"inode"));
    put(scan,"base_page_bytes",json_integer(c->page));
    put(scan,"file_pages",json_integer(pages));
    put(scan,"resident_before",json_integer(resident_before));
    json_object_set(scan,"order_fingerprint",get(ready,"order_fingerprint"));
    Json *placement=json_object_get(c->plan,"reader_placement");
    if (placement && repetition==1) json_object_set(scan,"reader_placement",placement);
    if (placement && !cpus) {
        json_object_set(scan,"reader_cpu",get(ready,"reader_cpu"));
        require(integer(scan,"reader_cpu")==integer(job,"cpu"),"single reader ran on an unexpected CPU");
    }
    if (cpus) {
        json_object_set(scan,"reader_cpus",cpus);
        json_object_set(scan,"reads_per_reader",get(scan,"expected_reads"));
        json_object_set(scan,"checksum_per_reader",get(scan,"expected_checksum"));
    }
    Count resident_after=integer(scan,"resident_after");
    if (resident_after>=0 && resident_after<pages)
        reject_residency(c,scan,geometry,pages,resident_after,repetition,"after_scan");
    /* Reject a cold scan before more worker requests can fail. Preserve
     * the raw row if inspection or per-reader validation fails instead. */
    retain_until_emit(scan);
    require(!!cpus==!!json_object_get(scan,"parallel_readers"),"unexpected mapping reader count");
    if (json_is_true(json_object_get(ready,"can_inspect_folios"))) {
        send_command(&w,"folios");
        Json *folios = event(&w,"folios",240);
        json_object_del(folios,"event");
        put(folios,"host_vmstat_after",mapping_reclaim_snapshot());
        put(scan,"folio_observation",folios);
    }
    if (!indexed && json_object_get(job,"reference_window_pages")) {
        Count width=integer(job,"reference_window_pages");
        g_autoptr(Json) ref=window_coverage(&w,width);
        Json *native=json_null();
        if (c->native>0) native=c->native==width ? json_incref(ref) : window_coverage(&w,c->native);
        const char *order=json_string_value(json_object_get(job,"access_order"));
        put(scan,"dense_coverage",json_pack("{s:s,s:O,s:o}","access_order",order ? order : "shuffled",
                                           "reference",ref,"native",native));
    }
    if (cpus) {
        g_autoptr(Json) totals=parallel_totals(scan);
        require(!json_object_update(scan,totals),"store parallel scan totals");
    }
    if (!profile) account_scan(c,scan);
    emit(c,json_incref(scan));
    if (!cpus) check_mapping_isolation(scan);
}

/* Each repetition restarts at the specified seed and column. Rotate whole
 * columns inside a row, preserving alignment and the placement boundary.
 * Explicit page permutations and irregular tile locations have their own
 * placement constraints. */
static Count column(Count offset,Count step,Count stride,Count length,Count pass)
{
    if (!pass || step<=0 || length<=0 || stride<length || offset<0 || offset>stride-length)
        return offset;
    Count slots=(stride-length-offset%step)/step+1;
    return offset%step+((offset/step+pass)%slots)*step;
}

static void advance_job(Json *job,Count pass,Count width,bool tile)
{
    if (scheduled_holes(job)) select_hole_count(job,pass);
    if (!pass) return;
    json_object_set_new(job,"seed",json_integer(pass_seed(integer(job,"seed"),pass)));
    if (json_object_get(job,"page_order")) {
        if (json_object_get(job,"placement_version") || json_is_string(get(job,"target_offset_pages")) ||
            strchr(string(job,"page_order"),',') ||
            integer(job,"stride_pages")>512) return;
    } else if (tile && g_strcmp0(json_string_value(json_object_get(job,"tile_pattern")),"irregular_tiles"))
        width=integer(job,"pages_per_region");
    else return;
    Count offset=column(integer(job,"target_offset_pages"),width,integer(job,"stride_pages"),
                        integer(job,"pages_per_region"),pass);
    json_object_set_new(job,"target_offset_pages",json_integer(offset));
}

static void mapping_cost(Case *c)
{
    Json *jobs=get(c->plan,"workloads");
    require(json_object_size(jobs)==1,"mapping cost requires one sparse generator");
    Json *job = get(jobs,"sparse");
    Count bytes = integer(job,"file_bytes"), pages = bytes/c->page;
    g_autofree char *path = g_build_filename(c->work,"sparse.bin",NULL);
    fixture_order(path,bytes,c->page,false,json_integer_value(json_object_get(job,"folio_order")));
    Worker helper=start_mapping_helper(c,path,pages);
    Json *mapping=get(c->plan,"mapping");
    Count width=json_integer_value(json_object_get(mapping,"placement_window_pages"));
    bool tile=json_is_true(json_object_get(mapping,"tile_column"));
    unsigned passes=MAX(c->passes,1u),diagnostic_pass=0;
    bool rotating=!c->passes && scheduled_holes(job);
    Worker w={0};
    for (unsigned i=0;scan_pending(c,i);i++) {
        unsigned pass=i%passes;
        g_autoptr(Json) input=json_copy(job);
        advance_job(input,rotating ? diagnostic_pass : pass,width,tile);
        g_autoptr(Json) indexed=NULL;
        if (json_object_get(input,"page_order")) indexed=prepare_placement(c,input,pages);
        if (json_object_get(input,"pte_layout")) indexed=prepare_partial_windows(c,input,pages);
        if (json_object_get(input,"sparse_pattern")) indexed=prepare_sparse_windows(c,input,pages);
        if (json_object_get(input,"dense_pattern")) indexed=prepare_dense_windows(c,input,pages);
        if (json_object_get(input,"locality_schedule")) indexed=prepare_sparse_dense(c,input,pages);
        if (json_object_get(input,"tile_pattern")) indexed=prepare_normal_tiles(c,input,pages);
        if (!pass) w=worker(c,"sparse",path,"--native");
        else send_command(&w,"next %" JSON_INTEGER_FORMAT " %" JSON_INTEGER_FORMAT,
                          indexed && !json_object_get(input,"pte_layout") ? 0 : integer(input,"target_offset_pages"),
                          integer(input,"seed"));
        mapping_scan(c,input,w,pages,i+1,indexed,&helper,false);
        if (rotating) diagnostic_pass=c->timed_ns ? diagnostic_pass+1 : 0;
        if (pass+1==passes) stop_worker(&w);
    }
    if (json_object_get(job,"locality_schedule")) {
        /* Replay pass one once per independent trial, after all scoring.
         * Keep the fixture and sharing helper alive across fresh readers. */
        g_autoptr(Json) indexed=prepare_sparse_dense(c,job,pages);
        for (unsigned i=0;i<c->opt->repetitions;i++) {
            Worker replay=worker(c,"sparse",path,"--native");
            replay.response_limit+=pages/512*160;
            mapping_scan(c,job,replay,pages,i+1,indexed,&helper,true);
            stop_worker(&replay);
        }
    }
    if (helper.pid) stop_worker(&helper);
}

static void resolve_mapping_cost(Case *c, Json *host)
{
    resolve_mapping_sharing(c);
    resolve_mmap(c,host);
    resolve_mapping_readers(c,host);
    if (json_is_true(json_object_get(get(c->plan,"mapping"),"tile_column")) &&
        !json_object_get(get(get(c->plan,"workloads"),"sparse"),"file_bytes")) return;
    Json *strict=json_object_get(get(c->plan,"mapping"),"require_order_0");
    require(!strict || json_is_boolean(strict),"mapping.require_order_0 must be boolean");
    Json *job=get(get(c->plan,"workloads"),"sparse");
    resolve_sparse_dense(c,job);
    if (json_object_get(job,"folio_order")) {
        Count order=integer(job,"folio_order");
        require(json_object_get(job,"pte_layout") && !strcmp(string(job,"generator"),"mmap_workload") &&
                order>=0 && order<=6 && (!order || !json_is_true(strict)),
                "folio order requires a C partial-window workload, order 0–6 and compatible order-0 checks");
        if (!c->opt->preview && (geteuid() || access("/proc/kpageflags",R_OK))) {
            Json *app=get(c->plan,"applicability");
            put(app,"status",json_string("unsupported"));
            add(get(app,"reasons"),json_string("folio order verification requires privileged PFN access"));
        }
    }
    resolve_partial_windows(c,job);
    if (json_object_get(job,"folio_order"))
        require(!(integer(job,"file_bytes")%(c->page<<integer(job,"folio_order"))),
                "file size must contain whole requested folios");
    resolve_sparse_windows(c,job);
    resolve_dense_windows(c,job);
    resolve_placement(c,job);
    resolve_normal_tiles(c,job);
    if (json_is_true(json_object_get(get(c->plan,"mapping"),"tile_column"))) {
        Count tile=integer(job,"pages_per_region"),stride=integer(job,"stride_pages");
        require(tile>=2 && tile<stride && stride%tile==0 && integer(job,"target_offset_pages")%tile==0 &&
                !strcmp(string(job,"access_order"),"sequential") && !json_object_get(job,"reference_window_pages"),
                "tile column requires complete separated tiles in row order");
    }
    if (json_object_get(job,"reference_window_pages"))
        require(integer(job,"reference_window_pages")>0,"reference_window_pages must be positive");
}

/* A native scan can qualify for a matched comparison without proving a window effect on its own. */
static const char *window_comparison_status(const Json *scan)
{
    if (json_object_get(scan,"reader_cpus")) return string(scan,"parallel_window_status");
    Json *obs=json_object_get(scan,"folio_observation");
    Count error, present, demand, compound;
    if (json_unpack(obs,"{s:I}","page_flags_errno",&error) || error<0) return "unverified";
    /* Only reclaim can invalidate this comparison. Older archives also
     * include pgmajfault in the snapshot taken after folio inspection. */
    Json *end=get(scan,"host_vmstat_after"), *later=json_object_get(obs,"host_vmstat_after");
    for (size_t i=0; i<G_N_ELEMENTS(reclaim_keys); i++) {
        const char *key=reclaim_keys[i];
        Json *value=json_object_get(end,key);
        if (!json_is_integer(value) || json_integer_value(value)<0 ||
            !json_equal(value,json_object_get(later,key))) return "unverified";
    }
    if (error) {
        if (json_integer_value(json_object_get(obs,"file_pmd_mapped_kib"))>0 ||
            json_integer_value(json_object_get(obs,"shmem_pmd_mapped_kib"))>0)
            return "excluded_large_folios";
        return "unverified";
    }
    if (json_unpack(obs,"{s:I,s:I,s:I}","present",&present,"demand_present",&demand,"compound_pages",&compound))
        return "unverified";
    Count page_kib=integer(scan,"base_page_bytes")/1024;
    if (present!=integer(scan,"rss_kib")/page_kib || demand!=integer(scan,"reads") ||
        compound<0 || compound>present)
        return "unverified";
    return compound ? "excluded_large_folios" : "eligible_order_0";
}

static Json *scan_report(const Json *native_scan)
{
    Count reads=integer(native_scan,"reads"), cpu=integer(native_scan,"cpu_ns");
    require(reads>0 && cpu>0,"missing sparse CPU time or demand reads");
    bool measured=json_object_get(native_scan,"file_pages") || json_object_get(native_scan,"resident_after") ||
                  json_object_get(native_scan,"input_blocks") || json_object_get(native_scan,"host_vmstat_before") ||
                  json_object_get(native_scan,"host_vmstat_after");
    if (measured) check_mapping_isolation(native_scan);
    else {
        Json *initial_rss=json_object_get(native_scan,"rss_before_kib");
        require(integer(native_scan,"major_faults")==0,"reader incurred major faults during the scan");
        require(!json_is_integer(initial_rss) || json_integer_value(initial_rss)==0,
                "file mapping already had resident entries before the scan");
    }
    Json *rss=json_object_get(native_scan,"rss_kib"), *ratio=json_null();
    Count page_bytes=json_integer_value(json_object_get(native_scan,"base_page_bytes"));
    if (page_bytes>0 && json_is_integer(rss) && json_integer_value(rss)>=0) {
        double mapped_pages=json_integer_value(rss)*1024.0/page_bytes;
        ratio=json_real(mapped_pages/reads);
    }
    return json_pack("{s:s,s:s,s:f,s:f,s:o,s:I,s:f,s:O,s:O,s:O,s:O}",
                     "isolation_status",measured ? "verified" : "unverified_legacy",
                     "window_comparison_status",measured ? window_comparison_status(native_scan) : "unverified",
                     "cpu_ms",cpu/1e6,"cpu_ns_per_page_read",(double)cpu/reads,
                     "mapped_pages_per_page_read",ratio,"reads",reads,
                     "elapsed_ms",numeric(native_scan,"elapsed_ns")/1e6,
                     "minor_faults",get(native_scan,"minor_faults"),"major_faults",get(native_scan,"major_faults"),
                     "mapping_rss_kib",rss ? rss : json_null(),"cycles",get(native_scan,"cycles"));
}

static void check_coverage(const Json *coverage, Count pages, Count reads, bool sequential)
{
    Count width=integer(coverage,"window_pages"), minimum=integer(coverage,"minimum_touches");
    Count complete=integer(coverage,"complete_windows"), dense=integer(coverage,"dense_windows");
    Count pairs=integer(coverage,"adjacent_pairs");
    require(width>0 && minimum==width && complete==pages/width &&
            dense>=0 && dense<=complete && dense<=reads/minimum && pairs>=0 && pairs<=MAX(0,dense-1),
            "invalid dense window coverage");
    if (sequential && reads==pages)
        require(dense==complete && pairs==MAX(0,complete-1),"full sequential scan missed a window or boundary");
}

/* A completed retry can be charged as major on a fully cached mapping.
 * Count it once in both the installation witness and the tile budget. */
static Count completed_faults(Count minor,Count major)
{
    require(minor>=0 && major>=0 && minor<=G_MAXINT64-major,"invalid completed fault count");
    return minor+major;
}

/* Proof of neighboring installs, independent of the anomaly verdict. Each
 * validated order-0 demand fault can supply at most one new PTE by itself.
 * Incidental faults make this test conservative. Equality is inconclusive. */
static void neighboring_installs(Json *row,Count mapped,Count minor,Count major)
{
    if (mapped<0 || minor<0 || major<0) return;
    put(row,"new_order0_ptes",json_integer(mapped));
    bool seen=mapped>completed_faults(minor,major);
    if (seen) put(row,"heuristic_exercised",json_true());
    put(row,"exercise_evidence",json_string(seen ? "more_new_ptes_than_faults" : "no_neighbor_install_witness"));
}

/* Only new manifests opt into this inference. Old archives must still
 * reproduce their original summaries exactly. */
void record_fault_around_evidence(Json *report,const Json *events)
{
    check_mapping_sharing(report,events);
    Json *rows=json_object_get(report,"individual");
    if (!rows) rows=json_object_get(report,"measurements");
    size_t i;
    Json *row;
    json_array_foreach(rows,i,row) {
        Json *s=json_array_get(json_object_get(events,"native_scan"),i);
        if (s) {
            if (g_strcmp0(json_string_value(json_object_get(row,"window_comparison_status")),"eligible_order_0")) {
                put(row,"exercise_evidence",json_string("order_0_unverified"));
                continue;
            }
            Count delta=integer(s,"rss_kib")-integer(s,"rss_before_kib");
            neighboring_installs(row,delta/(integer(s,"base_page_bytes")/1024),
                                  integer(s,"minor_faults"),integer(s,"major_faults"));
        } else if (json_object_get(events,"cache_scan")) {
            if (integer(row,"large_folio_pages")==0)
                neighboring_installs(row,integer(row,"final_mapped_order0"),integer(row,"minor"),integer(row,"major"));
            else put(row,"exercise_evidence",json_string("large_folios"));
        } else if (json_object_get(events,"pte_pair")) {
            /* Count the scored shared layout alone. The independent control
             * cannot establish activity in the contested layout. */
            Json *shared=get(row,"shared"), *value;
            size_t j;
            /* The PTE reader has already subtracted the initial population
             * for partially populated scans. Other scans start empty. */
            Count installed=0;
            if (json_object_get(shared,"initial_mapped"))
                installed=integer(shared,"new_ptes");
            else
                json_array_foreach(get(shared,"mapped"),j,value) installed+=json_integer_value(value);
            neighboring_installs(row,installed,integer(shared,"minor"),integer(shared,"major"));
        } else if (json_object_get(events,"ldap_search")) {
            /* The gated demand replay establishes the pages actually used.
             * Sampled folio orders alone cannot prove base-page coverage. */
            Json *replay=json_array_get(json_object_get(events,"ldap_fault_around"),i);
            Json *ev=json_object_get(replay,"evidence");
            bool seen=json_is_true(json_object_get(row,"mechanism_observed")) &&
                      json_integer_value(json_object_get(ev,"unused_native_mappings"))>0;
            if (seen) put(row,"heuristic_exercised",json_true());
            put(row,"exercise_evidence",json_string(seen ? "extra_mappings_vs_demand_replay" : "no_verified_extra_mappings"));
        }
    }
}

static void qualify_tile_column(Json *r, const Json *scan, const Json *tiles, const char *status)
{
    Count row=integer(tiles,"row_pages"),tile=integer(tiles,"tile_pages"),offset=integer(tiles,"offset_pages");
    Count pages=integer(scan,"file_pages"),page=integer(scan,"base_page_bytes"),reads=integer(scan,"reads");
    require(tile>=2 && row>tile && row%tile==0 && offset>=0 && offset<row && offset%tile==0 &&
            pages%row==0,"invalid tile column footprint");
    if (json_object_get(tiles,"job")) check_normal_tiles(scan,tiles);
    else require(reads==pages/row*tile*reader_count(scan),"incomplete tile column");
    const char *reader=string(tiles,"reader");
    require(!strcmp(reader,"numpy_tile_column") || !strcmp(reader,"mmap_workload"),"unknown tile column reader");
    if (!strcmp(reader,"numpy_tile_column")) {
        require(*string(scan,"numpy_version"),"missing NumPy version");
        require(integer(scan,"pixel_bytes")==reads*page,"incomplete raster reduction");
        json_object_set(r,"numpy_version",get(scan,"numpy_version"));
        json_object_set(r,"pixel_bytes",get(scan,"pixel_bytes"));
    }
    Count faults=completed_faults(integer(scan,"minor_faults"),integer(scan,"major_faults"));
    Count mapped=integer(scan,"rss_kib")/(page/1024);
    bool base=!strcmp(status,"eligible_order_0");
    /* With verified base pages, more new file PTEs than thread faults
     * witnesses neighboring installs even if incidental faults are counted. */
    int seen=base && mapped>faults ? 1 : -1;
    /* Small tiles and short partial spans may have fewer than four demands.
     * One fault per row already covers their entire requested span. */
    Count fault_budget=MAX(reads/4,pages/row*reader_count(scan));
    Qualification q={seen,base && pages/row>=3 ? (faults<=fault_budget && mapped-reads<=reads) : -1};
    if (seen>0) put(r,"heuristic_exercised",json_true());
    record_normal_qualification(r,q);
}

static void check_pass(const Json *first,const Json *scan,Count pass)
{
    const char *keys[]={"tile_column","placement","sparse_windows","partial_windows","dense_coverage","sparse_dense"};
    for (size_t i=0;i<G_N_ELEMENTS(keys);i++) {
        Json *shape=json_object_get(first,keys[i]), *current=json_object_get(scan,keys[i]);
        require(!!shape==!!current,"mapping type changed within measurement");
        if (!shape) continue;
        bool tile=!strcmp(keys[i],"tile_column");
        Json *job=json_object_get(shape,"job");
        g_autoptr(Json) expected=json_copy(job ? job : shape);
        if (job || !strcmp(keys[i],"placement"))
            advance_job(expected,pass,json_integer_value(json_object_get(shape,"window_pages")),tile);
        else if (tile) {
            Count size=integer(shape,"tile_pages");
            Count offset=column(integer(shape,"offset_pages"),size,integer(shape,"row_pages"),size,pass);
            json_object_set_new(expected,"offset_pages",json_integer(offset));
        }
        require(json_equal(expected,job ? get(current,"job") : current),"unexpected pass geometry or seed");
    }
}

static Json *summarize_scans(Json *scans, Count repetitions, Count passes, Count min_ms)
{
    Json *first=json_array_get(scans,0);
    if (!repetitions) {
        require(json_array_size(scans)==1 && !json_object_get(first,"repetition"),
                "expected one historical native scan or a declared repetition count");
        return scan_report(first);
    }
    require((size_t)repetitions==json_array_size(scans),"incomplete mapping-cost repetitions");
    const char *const same[]={"file_pages","base_page_bytes","inode"};
    const char *const demand[]={"reads","checksum","order_fingerprint"};
    Json *coverage=json_object_get(first,"dense_coverage");
    Json *tiles=json_object_get(first,"tile_column");
    Json *placement=json_object_get(first,"placement");
    Json *sparse=json_object_get(first,"sparse_windows");
    Json *mixed=json_object_get(first,"sparse_dense");
    Json *partial=json_object_get(first,"partial_windows");
    bool schedule=partial && scheduled_holes(get(partial,"job"));
    Count diagnostic_pass=0,elapsed=0,measurement=1;
    require(!!placement+!!tiles+!!coverage+!!sparse+!!partial+!!mixed<=1,"conflicting mapping evidence");
    Count readers=reader_count(first);
    require(readers>0,"empty mapping reader list");
    check_mapping_placement(first,readers);
    Json *plan=json_object_get(first,"reader_placement");
    if (coverage) {
        Count pages=integer(first,"file_pages"), reads=integer(first,"reads")/readers;
        bool sequential=!strcmp(string(coverage,"access_order"),"sequential");
        check_coverage(get(coverage,"reference"),pages,reads,sequential);
        Json *native=get(coverage,"native");
        if (!json_is_null(native)) check_coverage(native,pages,reads,sequential);
    }
    g_autoptr(Json) measurements=json_array();
    bool excluded=false, unverified=false;
    size_t i;
    Json *scan;
    json_array_foreach(scans,i,scan) {
        require(integer(scan,"repetition")==(Count)i+1,"missing, duplicate or out-of-order mapping repetition");
        Count pass=schedule && min_ms ? diagnostic_pass : (Count)i%passes;
        Json *reference=schedule && min_ms ? scan : json_array_get(scans,pass);
        if (pass || schedule) check_pass(first,scan,pass);
        for (size_t k=0;k<G_N_ELEMENTS(same);k++)
            require(json_equal(get(first,same[k]),get(scan,same[k])),"sparse fixture or access sequence changed between repetitions");
        for (size_t k=0;k<G_N_ELEMENTS(demand);k++)
            require(json_equal(get(reference,demand[k]),get(scan,demand[k])),"sparse fixture or access sequence changed between repetitions");
        require((!json_object_get(scan,"reader_cpus") && !json_object_get(first,"reader_cpus")) ||
                json_equal(json_object_get(scan,"reader_cpus"),json_object_get(first,"reader_cpus")),
                "mapping reader placement changed between passes");
        require(!i || !json_object_get(scan,"reader_placement"),"duplicate reader placement");
        if (plan && readers==1)
            require(json_equal(get(scan,"reader_cpu"),json_array_get(get(plan,"reader_cpus"),0)),
                    "single reader ran on an unexpected CPU");
        Json *r=scan_report(scan);
        if (readers>1) {
            double span=integer(scan,"elapsed_ns");
            if (integer(scan,"major_faults"))
                put(r,"major_fault_evidence",json_string("warm_no_block_input_unchanged_pgmajfault"));
            put(r,"touches_per_second",json_real(1e9*integer(scan,"reads")/span));
            put(r,"start_skew_us",json_real(integer(scan,"start_skew_ns")/1e3));
            put(r,"common_overlap_pct",json_real(100.0*integer(scan,"common_ns")/span));
        }
        require(!strcmp(string(r,"isolation_status"),"verified"),"missing isolation evidence in mapping repetition");
        Json *tiles=json_object_get(reference,"tile_column");
        Json *placement=json_object_get(reference,"placement");
        Json *sparse=json_object_get(reference,"sparse_windows");
        Json *partial=json_object_get(reference,"partial_windows");
        Json *coverage=json_object_get(reference,"dense_coverage");
        Json *current=json_object_get(scan,"dense_coverage");
        require((!current && !coverage) || json_equal(coverage,current),"dense coverage changed between repetitions");
        if (coverage) {
            if (json_object_get(coverage,"job") || json_object_get(coverage,"pair_basis") ||
                json_object_get(coverage,"demand")) {
                if (readers==1) check_dense_windows(scan,coverage);
                else {
                    /* Each lane's count and checksum were verified against the shared trace. */
                    g_autoptr(Json) one=json_copy(scan);
                    json_object_set(one,"reads",get(scan,"reads_per_reader"));
                    json_object_set(one,"checksum",get(scan,"checksum_per_reader"));
                    check_dense_windows(one,coverage);
                }
            }
            Count reads=integer(scan,"reads"),page_kib=integer(scan,"base_page_bytes")/1024;
            put(r,"minor_faults_per_1000_touches",json_real(1000.0*integer(scan,"minor_faults")/reads));
            put(r,"unused_mapped_pages",json_integer(integer(scan,"rss_kib")/page_kib-reads));
        }
        const char *status=string(r,"window_comparison_status");
        Json *shape=json_object_get(scan,"tile_column");
        require((!tiles && !shape) || json_equal(tiles,shape),"tile configuration changed between repetitions");
        if (tiles) qualify_tile_column(r,scan,tiles,status);
        Json *current_placement=json_object_get(scan,"placement");
        require((!placement && !current_placement) || json_equal(placement,current_placement),
                "placement configuration changed between repetitions");
        if (placement) qualify_placement(r,scan,placement,status);
        Json *current_sparse=json_object_get(scan,"sparse_windows");
        require((!sparse && !current_sparse) || json_equal(sparse,current_sparse),
                "sparse window configuration changed between repetitions");
        if (sparse) qualify_sparse_windows(r,scan,sparse,status);
        Json *locality=json_object_get(scan,"sparse_dense");
        require(!!locality==!!mixed && !json_object_get(scan,"region_profile"),"unexpected locality scan type");
        if (mixed) {
            require(json_equal(locality,get(reference,"sparse_dense")),"locality schedule changed across repetitions");
            check_sparse_dense(scan);
            Count mapped=integer(scan,"rss_kib")/(integer(scan,"base_page_bytes")/1024);
            put(r,"unused_mapped_pages",json_integer(mapped-integer(scan,"reads")));
        }
        Json *current_partial=json_object_get(scan,"partial_windows");
        require((!partial && !current_partial) || json_equal(partial,current_partial),
                "PTE preparation changed between repetitions");
        if (partial) {
            put(r,"minor_faults_per_1000_touches",json_real(1000.0*integer(scan,"minor_faults")/integer(scan,"reads")));
            if (schedule) {
                Count holes=16-integer(get(partial,"job"),"present_pages");
                put(r,"holes_per_window",json_integer(holes));
                put(r,"measurement",json_integer(measurement));
                put(r,"pass",json_integer(pass+1));
                bool known=!strcmp(status,"eligible_order_0") && json_is_integer(get(partial,"native_window_pages"));
                bool single=holes==1 && json_integer_value(get(partial,"native_window_pages"))==16 &&
                            integer(scan,"file_pages")>=48;
                put(r,"single_hole_exposure",known ? json_boolean(single) : json_null());
                if (min_ms) elapsed+=integer(scan,"elapsed_ns");
                if (min_ms ? elapsed>=min_ms*1000000LL : pass+1==passes) {
                    measurement++;
                    diagnostic_pass=elapsed=0;
                } else diagnostic_pass++;
            }
            if (json_object_get(scan,"private_writes")) {
                json_object_set(r,"private_writes",get(scan,"private_writes"));
                json_object_set(r,"numpy_version",get(scan,"numpy_version"));
            }
        }
        excluded |= !strcmp(status,"excluded_large_folios");
        unverified |= !strcmp(status,"unverified");
        put(r,"repetition",json_integer(i+1));
        add(measurements,r);
    }
    const char *const metrics[]={"cpu_ns_per_page_read","mapped_pages_per_page_read","cpu_ms","elapsed_ms","minor_faults",
                                 "major_faults","mapping_rss_kib","cycles","reads"};
    Json *report=repetitions==1 ? json_copy(json_array_get(measurements,0)) : json_object();
    json_object_del(report,"repetition");
    put(report,"repetitions",json_integer(repetitions));
    put(report,"isolation_status",json_string("verified"));
    put(report,"window_comparison_status",json_string(excluded ? "excluded_large_folios" :
                                                     unverified ? "unverified" : "eligible_order_0"));
    Json *stats=repetition_statistics(measurements,metrics,G_N_ELEMENTS(metrics));
    if (plan) require(!json_object_update(report,plan),"store reader placement");
    if (readers>1) {
        const char *rates[]={"touches_per_second","start_skew_us","common_overlap_pct"};
        g_autoptr(Json) more=repetition_statistics(measurements,rates,G_N_ELEMENTS(rates));
        json_object_update(stats,more);
        put(report,"threads",json_integer(readers));
        json_object_set(report,"reader_cpus",get(first,"reader_cpus"));
    }
    if (coverage) {
        const char *const rate[]={"minor_faults_per_1000_touches","unused_mapped_pages"};
        g_autoptr(Json) fault_stats=repetition_statistics(measurements,rate,G_N_ELEMENTS(rate));
        json_object_update(stats,fault_stats);
        json_object_set(report,"dense_coverage",coverage);
        /* A single policy can establish demand but cannot establish a performance loss. */
        put(report,"policy_comparison",json_string("not_run"));
        put(report,"anomaly_qualified",json_null());
    }
    if (partial) {
        Json *order=json_object_get(get(partial,"job"),"folio_order");
        if (order) json_object_set(report,"folio_order",order);
        const char *rates[]={"minor_faults_per_1000_touches"};
        g_autoptr(Json) faults=repetition_statistics(measurements,rates,G_N_ELEMENTS(rates));
        json_object_update(stats,faults);
        /* A single initial population cannot describe a changing schedule. */
        if (schedule) put(report,"by_hole_count",hole_statistics(scans,measurements));
        if (!schedule || (!min_ms && passes==1)) json_object_set(report,"partial_windows",partial);
        bool comparable=!excluded && !unverified && json_is_integer(get(partial,"native_window_pages"));
        bool exposed=json_integer_value(get(partial,"native_window_pages"))==16 &&
                     integer(get(partial,"job"),"present_pages")==15 && integer(first,"file_pages")>=48;
        if (schedule) exposed &= json_object_size(get(report,"by_hole_count"))==1;
        put(report,"single_hole_exposure",comparable ? json_boolean(exposed) : json_null());
        put(report,"anomaly_qualified",json_null());
        put(report,"policy_comparison",json_string("not_run"));
    }
    if (mixed) {
        const char *rates[]={"unused_mapped_pages"};
        g_autoptr(Json) unused=repetition_statistics(measurements,rates,1);
        json_object_update(stats,unused);
        json_object_set(report,"sparse_dense",mixed);
        put(report,"anomaly_qualified",json_null());
        put(report,"policy_comparison",json_string("not_run"));
    }
    put(report,"statistics",stats);
    json_object_set(report,"measurements",measurements);
    if (placement) {
        const char *rates[]={"minor_faults_per_region","mapped_pages_per_region"};
        g_autoptr(Json) per_row=repetition_statistics(measurements,rates,G_N_ELEMENTS(rates));
        json_object_update(stats,per_row);
        json_object_set(report,"placement",placement);
    }
    if (sparse) {
        const char *rates[]={"minor_faults_per_visited_window","unused_mapped_pages"};
        g_autoptr(Json) per_window=repetition_statistics(measurements,rates,G_N_ELEMENTS(rates));
        json_object_update(stats,per_window);
        json_object_set(report,"sparse_windows",sparse);
        put(report,"qualification_basis",json_string("behavioral_signature"));
    }
    if (tiles || placement || sparse) {
        summarize_qualification(report,measurements);
        put(report,"policy_comparison",json_string("not_run"));
    }
    return report;
}

static Json *native_mapping_summary(const Json *events, Count repetitions)
{
    Json *scans=get(events,"native_scan"), *first=json_array_get(scans,0);
    Json *report=summarize_scans(scans,repetitions,MAX(1,json_integer_value(json_object_get(events,"passes"))),
                                 json_integer_value(json_object_get(events,"min_timed_ms")));
    Json *profiles=json_object_get(events,"locality_profile"), *mixed=json_object_get(first,"sparse_dense");
    require(!!mixed==!!profiles,"missing or unexpected locality diagnostic");
    if (mixed) {
        bool balanced=json_object_get(get(mixed,"job"),"region_starts")!=NULL;
        Count expected=balanced ? integer(events,"locality_repetitions") : 1;
        require(expected>0 && json_array_size(profiles)==(size_t)expected,"incomplete locality diagnostics");
        bool excluded=false,unverified=false;
        Json *scan;
        size_t i;
        json_array_foreach(profiles,i,scan) {
            require(!integer(scan,"repetition") && (!balanced || integer(scan,"diagnostic_index")== (Count)i+1) &&
                    integer(scan,"inode")==integer(first,"inode") &&
                    integer(scan,"base_page_bytes")==integer(first,"base_page_bytes") &&
                    json_equal(mixed,get(scan,"sparse_dense")),"locality replay differs from first pass");
            check_mapping_isolation(scan);
            const char *status=window_comparison_status(scan);
            excluded|=!strcmp(status,"excluded_large_folios");
            unverified|=!strcmp(status,"unverified");
        }
        Json *summary=summarize_locality_profiles(profiles,balanced);
        put(summary,"window_comparison_status",json_string(excluded ? "excluded_large_folios" :
                                                          unverified ? "unverified" : "eligible_order_0"));
        put(report,"locality_profile",summary);
    }
    return report;
}

static void print_mapping_report(const char *name, const Json *report)
{
    Json *batches=json_object_get(report,"timed_batches");
    Json *profile=json_object_get(report,"locality_profile");
    if (profile) {
        Json *shape=get(report,"sparse_dense"), *stats=get(report,"statistics");
        printf("%s (%s, %"JSON_INTEGER_FORMAT" switches/pass)\n",name,
               string(get(shape,"job"),"locality_schedule"),integer(get(shape,"demand"),"transitions"));
        printf("Per-pass medians  %.3f ms elapsed, %.1f minor faults, %.1f unused mapped pages\n",
               numeric(get(stats,"elapsed_ms"),"median"),numeric(get(stats,"minor_faults"),"median"),
               numeric(get(stats,"unused_mapped_pages"),"median"));
        if (json_object_get(profile,"replays"))
            printf("Diagnostic replays  %"JSON_INTEGER_FORMAT" (pooled below)\n",integer(profile,"replays"));
        puts("Separate diagnostics  Regions    CPU ns/touch    Faults/region    Mapped/region");
        const char *key;
        Json *group;
        json_object_foreach(profile,key,group) if (json_is_object(group)) {
            printf("%-21s %7"JSON_INTEGER_FORMAT" %15.2f %16.2f",key,integer(group,"regions"),
                   numeric(group,"cpu_ns_per_touch"),numeric(group,"minor_faults_per_region"));
            if (json_object_get(group,"mapped_pages_per_region"))
                printf(" %16.2f\n",numeric(group,"mapped_pages_per_region"));
            else puts("          unknown");
        }
    }
    if (json_object_get(report,"oversubscribed"))
        printf("Reader placement: %" JSON_INTEGER_FORMAT " threads on %" JSON_INTEGER_FORMAT
               " of %" JSON_INTEGER_FORMAT " allowed logical CPUs%s\n",
               integer(report,"threads"),integer(report,"logical_cpus_used"),integer(report,"logical_cpus"),
               json_is_true(get(report,"oversubscribed")) ? " (oversubscribed)" : "");
    if (json_integer_value(json_object_get(report,"threads"))>1) {
        printf("%s (%" JSON_INTEGER_FORMAT " readers, per-pass statistics)\n",name,integer(report,"threads"));
        print_metric_statistics(get(report,"statistics"));
        if (batches) print_batches(name,batches);
        return;
    }
    if (batches) {
        print_batches(name,batches);
        Json *levels=json_object_get(report,"by_hole_count");
        if (levels) {
            puts("  Holes/window    CPU ns/touch    Minor faults/1k touches    n");
            for (int k=1;k<=8;k*=2) {
                char key[16];
                snprintf(key,sizeof(key),"%d",k);
                Json *level=json_object_get(levels,key);
                if (!level) continue;
                Json *stats=get(level,"statistics"),*cpu=get(stats,"cpu_ns_per_touch");
                printf("  %12d  %14.2f  %25.2f  %3"JSON_INTEGER_FORMAT"\n",k,numeric(cpu,"median"),
                       numeric(get(stats,"minor_faults_per_1000_touches"),"median"),integer(cpu,"n"));
            }
        }
        return;
    }
    Json *measurements=get(report,"measurements");
    Json *coverage=json_object_get(report,"dense_coverage");
    Json *partial=json_object_get(report,"partial_windows");
    const char *metric=(coverage || partial) ? "minor_faults_per_1000_touches" : "mapped_pages_per_page_read";
    if (json_array_size(measurements)==1) {
        printf("%s: %.1f ns CPU/page touched, %.2f %s (%.3f ms reader CPU, %"
               JSON_INTEGER_FORMAT " pages touched)\n",name,numeric(report,"cpu_ns_per_page_read"),
               numeric(report,metric),(coverage || partial) ? "minor faults/1,000 touches" : "mapped pages/page touched",
               numeric(report,"cpu_ms"),integer(report,"reads"));
    } else {
        printf("%s (%zu repetitions)\n",name,json_array_size(measurements));
        printf("%-12s %15s %18s\n","Scan","CPU ns/touch",(coverage || partial) ? "Minor faults/1k touches" : "Mapped pages/touch");
        size_t i;
        Json *row;
        json_array_foreach(measurements,i,row)
            printf("%-12zu %15.1f %18.2f\n",i+1,numeric(row,"cpu_ns_per_page_read"),numeric(row,metric));
        Json *stats=get(report,"statistics"), *cpu=get(stats,"cpu_ns_per_page_read"), *other=get(stats,metric);
        printf("%-12s %15.1f %18.2f\n","Median",numeric(cpu,"median"),numeric(other,"median"));
        printf("%-12s %15.1f %18.2f\n","Sample SD",numeric(cpu,"sample_stddev"),numeric(other,"sample_stddev"));
    }
    if (coverage) {
        Json *ref=get(coverage,"reference");
        printf("Demand in %" JSON_INTEGER_FORMAT "-page reference windows: %" JSON_INTEGER_FORMAT
               " fully read windows, %" JSON_INTEGER_FORMAT " adjacent fully read pairs\n",
               integer(ref,"window_pages"),integer(ref,"dense_windows"),integer(ref,"adjacent_pairs"));
    }
    if (json_object_get(report,"placement")) {
        Json *stats=get(report,"statistics"), *ok=get(report,"anomaly_qualified");
        printf("Per region (median)  %.2f minor faults, %.2f mapped pages. Split window %s\n",
               numeric(get(stats,"minor_faults_per_region"),"median"),
               numeric(get(stats,"mapped_pages_per_region"),"median"),
               json_is_true(ok) ? "observed" : json_is_false(ok) ? "absent" : "unverified");
    }
    Json *sparse=json_object_get(report,"sparse_windows");
    if (sparse) {
        Json *stats=get(report,"statistics");
        printf("%" JSON_INTEGER_FORMAT " reference windows, %.2f minor faults/window, %.0f unused mapped pages (medians)\n",
               integer(get(sparse,"demand"),"visited_windows"),
               numeric(get(stats,"minor_faults_per_visited_window"),"median"),
               numeric(get(stats,"unused_mapped_pages"),"median"));
    }
    if (partial) {
        Json *mask=get(partial,"population");
        printf("Initial PTEs %" JSON_INTEGER_FORMAT " present, %" JSON_INTEGER_FORMAT " missing\n",
               integer(mask,"initial_present"),integer(mask,"holes"));
    }
    printf("Window comparison %s\n",string(report,"window_comparison_status"));
}

static const Measurement mapping = {
    .name="mapping_cost", .repeatable=true, .resolve=resolve_mapping_cost, .run=mapping_cost,
    .events=(const char *const[]){"native_scan","mapping_helper","locality_profile",NULL}, .summarize=native_mapping_summary, .print=print_mapping_report,
    .prints_batches=true,
    .parameters=(const Parameter[]){
        {"mapping-sharing","mapping_sharing"},
        {"threads","mapping.threads"},
        {"stride-pages","workloads.sparse.stride_pages"},
        {"stride-tiles","workloads.sparse.stride_tiles"},
        {"target-offset-pages","workloads.sparse.target_offset_pages"},
        {"pages-per-region","workloads.sparse.pages_per_region"},
        {"reference-window-pages","workloads.sparse.reference_window_pages"},
        {"region-lengths","workloads.sparse.region_lengths"},
        {"placement-window-pages","mapping.placement_window_pages"},
        {"sparse-window-pages","workloads.sparse.sparse_window_pages"},
        {"window-offsets","workloads.sparse.window_offsets"},
        {"window-densities","workloads.sparse.window_densities"},
        {"pte-layout","workloads.sparse.pte_layout"},
        {"folio-order","workloads.sparse.folio_order"},
        {"present-pages","workloads.sparse.present_pages"},
        {"hole-start","workloads.sparse.hole_start"},
        {"page-order","workloads.sparse.page_order"},
        {"tile-pattern","workloads.sparse.tile_pattern"},
        {"access-order","workloads.sparse.access_order"},
        {"seed","workloads.sparse.seed"},
        {"file-size-fraction","workloads.sparse.file_size_fraction"},
        {"advice","mapping.advice"},
        {"require-order-0","mapping.require_order_0"},
        {"fraction-of-ram","resources.memory_budget.fraction_of_ram"},
        {"budget-min","resources.memory_budget.min"},
        {"budget-max","resources.memory_budget.max"},
        {NULL,NULL}
    },
};
REGISTER_MEASUREMENT(mapping);
