#include "hb.h"
#include "order_fingerprint.h"

/* The reference width stays fixed when a host or policy changes its window. */
enum { GROUP = 16, MIX = 4 };
enum Pattern { CONTIGUOUS, SEEDED, DISPERSED, EMPTY, SINGLE, VARIABLE };

typedef struct {
    enum Pattern pattern;
    unsigned present, start;
    uint32_t seed, mix_seed;
    unsigned mix[MIX];
} Layout;

static void shuffle(unsigned *values,unsigned count,uint32_t *seed)
{
    for (unsigned i=count-1;i;i--) {
        unsigned k=xorshift32(seed)%(i+1),tmp=values[i];
        values[i]=values[k];
        values[k]=tmp;
    }
}

bool scheduled_holes(const Json *job)
{
    return !g_strcmp0(json_string_value(json_object_get(job,"present_pages")),"balanced") ||
           json_is_true(json_object_get(job,"scheduled_holes"));
}

/* Each four-pass block uses an independent permutation. Keep the count
 * stream separate from the existing per-window placement draws. */
void select_hole_count(Json *job,Count pass)
{
    unsigned counts[]={1,2,4,8};
    uint32_t seed=(uint32_t)integer(job,"seed") ^ UINT32_C(0x9e3779b9);
    seed=pass_seed(seed ? seed : 1,pass/G_N_ELEMENTS(counts));
    shuffle(counts,G_N_ELEMENTS(counts),&seed);
    put(job,"scheduled_holes",json_true());
    put(job,"present_pages",json_integer(GROUP-counts[pass%G_N_ELEMENTS(counts)]));
}

static Layout layout(const Json *job)
{
    const char *name=string(job,"pte_layout"),*reader=string(job,"generator");
    /* Reserve the largest possible private footprint for a scheduled job.
     * Workers receive the concrete occupancy for the current pass. */
    bool plan=!g_strcmp0(json_string_value(get(job,"present_pages")),"balanced");
    if (scheduled_holes(job)) require(!strcmp(name,"seeded"),"balanced occupancy requires seeded PTE placement");
    Count n=plan ? GROUP-1 : integer(job,"present_pages");
    Count start=json_object_get(job,"hole_start") ? integer(job,"hole_start") : 0;
    Count seed=integer(job,"seed");
    require(!json_object_get(job,"page_order") && !json_object_get(job,"sparse_pattern") &&
            !json_object_get(job,"dense_pattern") && !json_object_get(job,"reference_window_pages") &&
            (!strcmp(reader,"mmap_workload") || !strcmp(reader,"numpy_tile_column")) &&
            integer(job,"stride_pages")==GROUP && integer(job,"pages_per_region")==GROUP &&
            !integer(job,"target_offset_pages") && !strcmp(string(job,"access_order"),"sequential"),
            "partial windows require a complete sequential scan in groups of 16 pages");
    require(n>=0 && n<GROUP && start>=0 && start<GROUP && seed>0 && seed<=UINT32_MAX,
            "invalid present_pages, hole_start or nonzero 32-bit seed");
    Layout l={.present=n,.start=start,.seed=seed,.mix_seed=seed,
              .mix={EMPTY,SINGLE,CONTIGUOUS,DISPERSED}};
    if (!strcmp(name,"contiguous")) l.pattern=CONTIGUOUS;
    else if (!strcmp(name,"seeded")) l.pattern=SEEDED;
    else if (!strcmp(name,"dispersed")) l.pattern=DISPERSED;
    else if (!strcmp(name,"variable")) l.pattern=VARIABLE;
    else fail("pte_layout must be contiguous, seeded, dispersed or variable");
    if (l.pattern==CONTIGUOUS || l.pattern==VARIABLE)
        require(start<=n,"contiguous holes must fit within 16 pages");
    if (l.pattern==DISPERSED || l.pattern==VARIABLE)
        require(n>=GROUP/2 && n<=GROUP-2,"dispersed holes need 8 to 14 present pages");
    return l;
}

/* Keep the mix independent of the number of draws used to place holes. */
static enum Pattern next_pattern(Layout *l,Count group)
{
    if (l->pattern!=VARIABLE) return l->pattern;
    if (!(group%MIX)) shuffle(l->mix,MIX,&l->mix_seed);
    return l->mix[group%MIX];
}

void resolve_partial_windows(Case *c,const Json *job)
{
    if (!json_object_get(job,"pte_layout")) {
        require(!json_object_get(job,"present_pages") && !json_object_get(job,"hole_start"),
                "PTE parameters require a partial-window workload");
        return;
    }
    Layout l=layout(job);
    Count bytes=integer(job,"file_bytes"),groups=bytes/c->page/GROUP;
    require(!json_object_get(get(c->plan,"mapping"),"tile_column"),"conflicting mapping geometry");
    if (l.pattern==VARIABLE && !strcmp(string(get(c->plan,"applicability"),"status"),"ready"))
        require(groups>=MIX,"variable occupancy needs at least four complete windows");
    if (strcmp(string(job,"generator"),"numpy_tile_column")) return;
    Count present=groups*l.present;
    if (l.pattern==VARIABLE) {
        present=0;
        for (Count i=0;i<groups;i++) {
            enum Pattern p=next_pattern(&l,i);
            present+=p==EMPTY ? 0 : p==SINGLE ? GROUP-1 : l.present;
        }
    }
    Count copies=present*c->page;
    require(bytes<=G_MAXINT64-copies,"private mapping footprint overflow");
    put(c->plan,"private_copy_bytes",json_integer(copies));
    put(c->plan,"working_bytes_with_pressure",json_integer(bytes+copies));
}

/* Set a bit for each missing PTE. Seeded masks preserve the original permutation. */
static unsigned missing(Layout *l,enum Pattern pattern)
{
    unsigned n=GROUP-l->present;
    if (pattern==EMPTY) return (1U<<GROUP)-1;
    if (pattern==CONTIGUOUS) return ((1U<<n)-1)<<l->start;
    if (pattern==SINGLE) n=1;
    unsigned bits=0;
    if (pattern==DISPERSED) {
        /* Sample n sorted positions in a shorter row, then insert one gap per pair. */
        unsigned choices=GROUP-n+1,rank=0;
        for (unsigned i=0;i<choices && rank<n;i++) {
            if (xorshift32(&l->seed)%(choices-i)>=n-rank) continue;
            bits|=1U<<(i+rank);
            rank++;
        }
    } else {
        unsigned order[GROUP];
        for (unsigned i=0;i<GROUP;i++) order[i]=i;
        shuffle(order,GROUP,&l->seed);
        for (unsigned i=0;i<n;i++) bits|=1U<<order[i];
    }
    return bits;
}

/* One byte per page. The C reader drops zeroes. NumPy writes ones privately. */
static Json *population(const Json *job,Count pages,const char *path)
{
    Layout l=layout(job);
    require(pages>0 && pages%GROUP==0 && (l.pattern!=VARIABLE || pages/GROUP>=MIX),
            "incomplete PTE group or occupancy mix");
    bool update=!strcmp(string(job,"generator"),"numpy_tile_column");
    g_autofree guint8 *mask=g_malloc0(pages);
    Count sum=0,present=0,empty=0,single=0,contiguous=0,dispersed=0,other=0;
    Count covers[GROUP+1]={0};
    uint64_t hash=ORDER_FINGERPRINT_INITIAL;
    for (Count base=0;base<pages;base+=GROUP) {
        unsigned bits=missing(&l,next_pattern(&l,base/GROUP));
        unsigned first=__builtin_ctz(bits),last=31-__builtin_clz(bits),width=1;
        while (width<=(first^last)) width*=2;
        covers[width]++;
        if (bits==(1U<<GROUP)-1) empty++;
        else if (first==last) single++;
        else if (bits==((1U<<(last-first+1))-1)<<first) contiguous++;
        else if (!(bits&(bits>>1))) dispersed++;
        else other++;
        for (unsigned i=0;i<GROUP;i++) {
            bool set=!(bits&(1U<<i));
            Count page=base+i;
            mask[page]=set;
            present+=set;
            sum+=update && set ? 255 : 1+page%251;
        }
        hash=order_fingerprint_add(hash,base/GROUP);
    }
    if (path && !g_file_set_contents(path,(const char *)mask,pages,NULL)) fail("write PTE mask");
    g_autofree char *digest=g_compute_checksum_for_data(G_CHECKSUM_SHA256,mask,pages);
    Json *result=json_pack("{s:I,s:I,s:I,s:s,s:o}","initial_present",present,"holes",pages-present,
                           "expected_checksum",sum,"mask_sha256",digest,"order_fingerprint",json_sprintf("%016jx",(uintmax_t)hash));
    put(result,"window_counts",json_pack("{s:I,s:I,s:I,s:I,s:I}","empty",empty,"single",single,
                                         "contiguous",contiguous,"dispersed",dispersed,"other",other));
    put(result,"aligned_cover_pages",json_pack("{s:I,s:I,s:I,s:I,s:I}","1",covers[1],"2",covers[2],
                                              "4",covers[4],"8",covers[8],"16",covers[16]));
    return result;
}

Json *prepare_partial_windows(Case *c,const Json *job,Count pages)
{
    g_autofree char *path=g_build_filename(c->work,"pte-mask",NULL);
    g_autoptr(Json) mask=population(job,pages,path);
    if (json_object_get(c->plan,"private_copy_bytes")) {
        Count budget=integer(c->plan,"private_copy_bytes"), copies=integer(mask,"initial_present")*c->page;
        require(scheduled_holes(job) ? copies<=budget && copies==pages/GROUP*integer(job,"present_pages")*c->page
                                     : copies==budget,"private copy budget differs from PTE mask");
    }
    return json_pack("{s:O,s:O,s:O}","job",job,"native_window_pages",get(c->plan,"native_window_pages"),
                     "population",mask);
}

void check_partial_windows(const Json *scan,const Json *shape)
{
    Json *job=get(shape,"job");
    Count pages=integer(scan,"file_pages"),kib=integer(scan,"base_page_bytes")/1024;
    g_autoptr(Json) expected=population(job,pages,NULL);
    /* Older contiguous and seeded archives predate both histograms. */
    if (!json_object_get(get(shape,"population"),"window_counts") &&
        (!strcmp(string(job,"pte_layout"),"contiguous") || !strcmp(string(job,"pte_layout"),"seeded"))) {
        json_object_del(expected,"window_counts");
        json_object_del(expected,"aligned_cover_pages");
    }
    Json *width=get(shape,"native_window_pages");
    require(json_is_null(width) || (json_is_integer(width) && json_integer_value(width)>0),
            "invalid native window");
    require(json_equal(expected,get(shape,"population")) && integer(scan,"base_page_phase")==0 &&
            integer(scan,"rss_before_kib")==integer(expected,"initial_present")*kib &&
            integer(scan,"rss_kib")==pages*kib && integer(scan,"reads")==pages &&
            integer(scan,"checksum")==integer(expected,"expected_checksum") &&
            integer(scan,"verified_pte_pages")==pages &&
            !strcmp(string(scan,"order_fingerprint"),string(expected,"order_fingerprint")),
            "initial PTE mask, mapping alignment, page order or scan result changed");
    if (!strcmp(string(job,"generator"),"numpy_tile_column"))
        require(integer(scan,"private_writes")==integer(expected,"initial_present") &&
                integer(scan,"verified_samples")==pages && *string(scan,"numpy_version"),
                "missing NumPy correction or column verification");
}

/* A pass is a unit of work, not an independent measurement. Pool touches
 * for the same hole count within a repetition before computing statistics. */
Json *hole_statistics(Json *scans,Json *measurements)
{
    const char *metrics[]={"cpu_ns_per_touch","elapsed_ns_per_touch","minor_faults_per_1000_touches"};
    Json *by_count=json_object();
    for (unsigned holes=1;holes<=8;holes*=2) {
        g_autoptr(Json) rows=json_array();
        Count group=0,passes=0,touches=0;
        double cpu=0,elapsed=0,faults=0;
        size_t i;
        Json *r;
        json_array_foreach(measurements,i,r) {
            if (integer(r,"holes_per_window")==holes) {
                Json *s=json_array_get(scans,i);
                group=integer(r,"measurement");
                passes++;
                touches+=integer(s,"reads");
                cpu+=integer(s,"cpu_ns");
                elapsed+=integer(s,"elapsed_ns");
                faults+=integer(s,"minor_faults");
            }
            if (!passes || (i+1<json_array_size(measurements) &&
                integer(json_array_get(measurements,i+1),"measurement")==group)) continue;
            add(rows,json_pack("{s:I,s:I,s:I,s:f,s:f,s:f}","measurement",group,"passes",passes,"touches",touches,
                               metrics[0],cpu/touches,metrics[1],elapsed/touches,metrics[2],1000*faults/touches));
            passes=touches=0;
            cpu=elapsed=faults=0;
        }
        if (!json_array_size(rows)) continue;
        char key[16];
        snprintf(key,sizeof(key),"%u",holes);
        put(by_count,key,json_pack("{s:O,s:o}","individual",rows,"statistics",
                                   repetition_statistics(rows,metrics,G_N_ELEMENTS(metrics))));
    }
    return by_count;
}
