#include "hb.h"
#include "order_fingerprint.h"

enum { REGION=512, DENSE=128, SPARSE=8, STEP=64, WIDTH=16, STARTS=REGION/DENSE };

static bool interleaved(const Json *job)
{
    const char *s=string(job,"locality_schedule");
    require(!strcmp(s,"phased") || !strcmp(s,"interleaved"),"expected phased or interleaved locality schedule");
    require(!strcmp(string(job,"generator"),"mmap_workload") &&
            integer(job,"stride_pages")==REGION && integer(job,"reference_window_pages")==WIDTH &&
            integer(job,"seed")>0 && integer(job,"seed")<=UINT32_MAX,
            "sparse_dense requires 512-page regions, a 16-page reference and a nonzero 32-bit seed");
    return !strcmp(s,"interleaved");
}

static Count regions(Count pages)
{
    require(pages>=4*REGION && pages<=UINT32_MAX && pages%(4*REGION)==0,
            "sparse_dense requires a positive multiple of four complete 512-page regions");
    return pages/REGION;
}

void resolve_sparse_dense(Case *c,const Json *job)
{
    const char *name=string(c->plan,"name");
    bool phased=!strcmp(name,"sparse_dense_phased"),alternate=!strcmp(name,"sparse_dense_interleaved");
    if (!phased && !alternate) {
        require(!json_object_get(job,"locality_schedule"),"locality_schedule requires a sparse_dense case");
        return;
    }
    require(interleaved(job)==alternate,"locality schedule must match the selected interaction");
    require(!strcmp(string(job,"region_starts"),"balanced"),"sparse_dense requires balanced region starts");
    const char *conflicts[]={"dense_pattern","sparse_pattern","tile_pattern","page_order","pte_layout",
                             "access_order","target_offset_pages","pages_per_region","reader_cpus"};
    for (size_t i=0;i<G_N_ELEMENTS(conflicts);i++)
        require(!json_object_get(job,conflicts[i]),"sparse_dense uses a fixed single-reader geometry");
    if (!strcmp(string(get(c->plan,"applicability"),"status"),"ready"))
        regions(integer(job,"file_bytes")/c->page);
}

/* Shuffle once, then assign even slots to dense demand and odd slots to sparse.
 * Both schedules consume each stream in the same order. */
static Count slot(Count i,Count n,bool alternate)
{
    if (alternate) return i;
    if (i<n/4) return 2*i;
    if (i<3*n/4) return 2*(i-n/4)+1;
    return 2*(i-n/2);
}

static void shuffle(uint32_t *values,Count n,uint32_t *seed)
{
    for (Count i=n-1;i>0;i--) {
        Count j=xorshift32(seed)%(i+1);
        uint32_t tmp=values[j];
        values[j]=values[i];
        values[i]=tmp;
    }
}

/* Use the same multiset even when a custom file has only two regions per
 * stream. Shuffle each stream before the schedule interleaves them. */
static uint32_t *balanced_starts(Count half,uint32_t *seed)
{
    uint32_t offsets[STARTS];
    for (unsigned i=0;i<STARTS;i++) offsets[i]=i*DENSE;
    shuffle(offsets,STARTS,seed);
    uint32_t *starts=g_new(uint32_t,2*half);
    for (Count i=0;i<half;i++) starts[i]=starts[i+half]=offsets[i%STARTS];
    shuffle(starts,half,seed);
    shuffle(starts+half,half,seed);
    return starts;
}

static Json *sequence(const Json *job,Count pages,const char *path,const Json *profile)
{
    Count n=regions(pages),reads=0,sum=0;
    bool alternate=interleaved(job);
    uint32_t seed=integer(job,"seed");
    g_autofree uint32_t *ids=g_new(uint32_t,n);
    for (Count i=0;i<n;i++) ids[i]=i;
    shuffle(ids,n,&seed);
    /* Only archives predating balanced starts used fixed offsets 0 and 8. */
    bool balanced=json_object_get(job,"region_starts")!=NULL;
    require(!balanced || !strcmp(string(job,"region_starts"),"balanced"),"unknown region starts");
    g_autofree uint32_t *starts=balanced ? balanced_starts(n/2,&seed) : NULL;
    g_autofree uint64_t *order=path ? g_new(uint64_t,n/2*(DENSE+SPARSE)) : NULL;
    uint64_t hash=ORDER_FINGERPRINT_INITIAL;
    uint64_t streams[]={ORDER_FINGERPRINT_INITIAL,ORDER_FINGERPRINT_INITIAL};
    for (Count i=0;i<n;i++) {
        Count k=slot(i,n,alternate),id=ids[k],sparse=k%2,count=sparse ? SPARSE : DENSE;
        Count start=balanced ? starts[sparse*(n/2)+k/2] : (sparse ? 8 : 0);
        if (profile) {
            Json *r=json_array_get(profile,i);
            require(integer(r,"region")==id && integer(r,"reads")==count,"wrong diagnostic region or demand");
            if (balanced) require(integer(r,"first_offset")==start,"wrong diagnostic first offset");
        }
        for (Count j=0;j<count;j++) {
            uint64_t p=id*REGION+(sparse ? (start+j*STEP)%REGION : start+j);
            if (order) order[reads]=p;
            streams[sparse]=order_fingerprint_add(streams[sparse],p);
            hash=order_fingerprint_add(hash,p);
            sum+=1+p%251;
            reads++;
        }
    }
    if (path) {
        g_autoptr(GError) error=NULL;
        if (!g_file_set_contents(path,(char *)order,reads*sizeof(*order),&error))
            fail("write sparse_dense page list: %s",error->message);
    }
    return json_pack("{s:I,s:I,s:I,s:I,s:o,s:o,s:o}",
        "regions",n,"transitions",alternate ? n-1 : (Count)2,"expected_reads",reads,"expected_checksum",sum,
        "dense_fingerprint",json_sprintf("%016" PRIx64,streams[0]),
        "sparse_fingerprint",json_sprintf("%016" PRIx64,streams[1]),
        "order_fingerprint",json_sprintf("%016" PRIx64,hash));
}

Json *prepare_sparse_dense(Case *c,const Json *job,Count pages)
{
    g_autofree char *path=g_build_filename(c->work,"page-list",NULL);
    return json_pack("{s:O,s:O,s:o}","job",job,"native_window_pages",get(c->plan,"native_window_pages"),
                     "demand",sequence(job,pages,path,NULL));
}

void check_sparse_dense(const Json *scan)
{
    Json *shape=get(scan,"sparse_dense"), *job=get(shape,"job");
    Count pages=integer(scan,"file_pages"),size=integer(scan,"base_page_bytes");
    require(size>=1024 && pages>0 && pages<=G_MAXINT64/size && pages*size==integer(job,"file_bytes"),
            "invalid sparse_dense file size");
    Json *profile=json_object_get(scan,"region_profile");
    if (profile) require(json_array_size(profile)==(size_t)regions(pages),"incomplete locality profile");
    g_autoptr(Json) demand=sequence(job,pages,NULL,profile);
    require(json_equal(demand,get(shape,"demand")) && !integer(scan,"base_page_phase") &&
            integer(scan,"reads")==integer(demand,"expected_reads") &&
            integer(scan,"checksum")==integer(demand,"expected_checksum") &&
            json_equal(get(scan,"order_fingerprint"),get(demand,"order_fingerprint")),
            "sparse_dense order, checksum, alignment or demand mismatch");
}

typedef struct { Count n,reads,cpu,minor,mapped,matches; } Group;

static void observe(Group *g,Count reads,Count cpu,Count minor,Count mapped)
{
    g->n++;
    g->reads+=reads;
    g->cpu+=cpu;
    g->minor+=minor;
    g->mapped+=mapped;
    /* A reference count, never a condition for accepting a host policy. */
    g->matches+=minor==DENSE/WIDTH && mapped==DENSE;
}

static Json *costs(Group g,bool have_maps)
{
    Json *result=json_pack("{s:I,s:I,s:f,s:f}","regions",g.n,"reads",g.reads,
                           "cpu_ns_per_touch",(double)g.cpu/g.reads,"minor_faults_per_region",(double)g.minor/g.n);
    if (have_maps) {
        put(result,"regions_matching_16_page_counts",json_integer(g.matches));
        put(result,"mapped_pages_per_region",json_real((double)g.mapped/g.n));
        put(result,"unused_mapped_pages",json_integer(g.mapped-g.reads));
        put(result,"mapping_utilization",json_real((double)g.reads/g.mapped));
    }
    return result;
}

enum { D, S, DS, SD, DD, SS, TOTAL };
static const char *const names[]={"dense","sparse","dense_to_sparse","sparse_to_dense","dense_to_dense","sparse_to_sparse"};

/* Reset the predecessor and check each counter budget within its own replay. */
static bool profile_groups(const Json *scan,Group *groups)
{
    check_sparse_dense(scan);
    Json *rows=get(scan,"region_profile"), *row;
    bool maps=json_is_integer(get(json_array_get(rows,0),"mapped_pages"));
    Count remaining=integer(scan,"cpu_ns");
    size_t i;
    bool previous=false;
    json_array_foreach(rows,i,row) {
        Count reads=integer(row,"reads"),minor=integer(row,"minor_faults"),cpu=integer(row,"cpu_ns");
        Count mapped=maps ? integer(row,"mapped_pages") : 0;
        require(cpu>0 && cpu<=remaining,"locality region CPU exceeds scan budget or is nonpositive");
        remaining-=cpu;
        require(minor>=0 && minor<=REGION &&
                (maps ? mapped>=reads && mapped<=REGION : json_is_null(get(row,"mapped_pages"))),
                "invalid locality region counters");
        bool sparse=reads==SPARSE;
        observe(&groups[sparse ? S : D],reads,cpu,minor,mapped);
        if (i) {
            int transition=previous ? (sparse ? SS : SD) : (sparse ? DS : DD);
            observe(&groups[transition],reads,cpu,minor,mapped);
        }
        previous=sparse;
    }
    require(groups[D].minor+groups[S].minor<=integer(scan,"minor_faults") &&
            (!maps || groups[D].mapped+groups[S].mapped==integer(scan,"rss_kib")/(integer(scan,"base_page_bytes")/1024)),
            "locality profile totals disagree with scan");
    return maps;
}

Json *summarize_locality_profiles(const Json *profiles,bool balanced)
{
    Group totals[TOTAL]={0};
    g_autoptr(Json) samples=json_object();
    bool maps=true;
    size_t i;
    Json *scan;
    json_array_foreach(profiles,i,scan) {
        Group groups[TOTAL]={0};
        bool observed=profile_groups(scan,groups);
        maps&=observed;
        for (int b=0;b<TOTAL;b++) if (groups[b].n) {
            Group *t=&totals[b],g=groups[b];
            require(g.cpu<=G_MAXINT64-t->cpu,"locality CPU total overflow");
            t->n+=g.n;
            t->reads+=g.reads;
            t->cpu+=g.cpu;
            t->minor+=g.minor;
            t->mapped+=g.mapped;
            t->matches+=g.matches;
            if (!i) put(samples,names[b],json_array());
            add(get(samples,names[b]),costs(g,observed));
        }
    }
    Json *out=json_object();
    if (balanced) put(out,"replays",json_integer(json_array_size(profiles)));
    for (int b=0;b<TOTAL;b++) if (totals[b].n) {
        Json *group=costs(totals[b],maps);
        if (balanced) {
            const char *const metrics[]={"cpu_ns_per_touch","minor_faults_per_region","mapped_pages_per_region"};
            Json *individual=get(samples,names[b]);
            json_object_set(group,"individual",individual);
            put(group,"statistics",repetition_statistics(individual,metrics,maps ? 3 : 2));
        }
        put(out,names[b],group);
    }
    return out;
}
