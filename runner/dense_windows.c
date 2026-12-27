#include "hb.h"
#include "order_fingerprint.h"

typedef struct {
    Count stride, regions, nlengths, lengths[32];
    bool backward, shuffled, variable;
    enum { AT_ZERO, RUN_ALIGNED, FIXED_GRID } placement;
} DenseLayout;

static bool aligned_length(Count n,Count stride)
{
    return n>=32 && !(n&(n-1)) && n<stride && stride%n==0;
}

/* Keep the 16-page grid independent of the active and reporting widths. */
enum { START_GRID = 16 };

static DenseLayout layout(const Json *job,Count pages)
{
    const char *pattern=string(job,"dense_pattern"),*reader=string(job,"generator");
    DenseLayout l={.stride=integer(job,"stride_pages"),.backward=!strcmp(pattern,"backward"),
                   .shuffled=!strcmp(pattern,"shuffled"),.variable=!strcmp(pattern,"variable_density")};
    bool mixed_order=!strcmp(pattern,"shuffled_clusters");
    bool cluster=mixed_order || !strcmp(pattern,"clustered");
    l.shuffled |= mixed_order;
    const char *offset=json_string_value(get(job,"target_offset_pages"));
    if (!g_strcmp0(offset,"aligned")) l.placement=RUN_ALIGNED;
    else if (!g_strcmp0(offset,"random")) l.placement=FIXED_GRID;
    require(l.placement!=AT_ZERO ? cluster || l.variable : !offset && integer(job,"target_offset_pages")==0,
            "only separated dense runs support aligned or random starts, otherwise use offset 0");
    require(l.backward || l.shuffled || l.variable || cluster,"unknown dense pattern");
    require((!strcmp(reader,"mmap_workload") || !strcmp(reader,"numpy_tile_column")) &&
            !strcmp(string(job,"access_order"),"sequential") &&
            integer(job,"reference_window_pages")>0,"invalid dense reader, region order, offset or reference width");
    require(l.stride>=START_GRID && !(l.stride&(l.stride-1)) && l.stride<=UINT32_MAX &&
            pages>=0 && pages<=UINT32_MAX && !(pages%l.stride),"dense file requires complete power-of-two regions");
    require(integer(job,"seed")>0 && integer(job,"seed")<=UINT32_MAX,"use a nonzero 32-bit dense seed");
    require(!!json_object_get(job,"region_lengths")==l.variable &&
            !!json_object_get(job,"pages_per_region")!=l.variable,"incompatible dense region lengths");
    l.regions=pages/l.stride;
    if (l.variable) {
        g_auto(GStrv) parts=g_strsplit(string(job,"region_lengths"),",",-1);
        l.nlengths=g_strv_length(parts);
        require(l.nlengths>=2 && l.nlengths<=(Count)G_N_ELEMENTS(l.lengths) &&
                (!pages || l.regions>=l.nlengths),"need at least two lengths and one region per length");
        for (Count i=0;i<l.nlengths;i++) {
            char *end;
            Count n=g_ascii_strtoll(parts[i],&end,10);
            require(end!=parts[i] && !*end && aligned_length(n,l.stride) && (!i || n>l.lengths[i-1]),
                    "lengths must increase and be powers of two from 32 up to half the stride");
            l.lengths[i]=n;
        }
    } else {
        l.nlengths=1;
        l.lengths[0]=integer(job,"pages_per_region");
        require(cluster ? aligned_length(l.lengths[0],l.stride) :
                l.lengths[0]==l.stride && (!l.shuffled || l.stride>=32),
                "dense clusters need aligned runs and gaps, backward and shuffled scans need full regions");
    }
    return l;
}

void resolve_dense_windows(Case *c,const Json *job)
{
    if (!json_object_get(job,"dense_pattern")) {
        require(!json_object_get(job,"region_lengths"),"region_lengths requires variable-density dense access");
        return;
    }
    require(!json_object_get(job,"sparse_pattern") && !json_object_get(job,"page_order"),
            "conflicting dense page orders");
    layout(job,integer(job,"file_bytes")/c->page);
}

static void shuffle(uint64_t *v,Count n,uint32_t *state)
{
    while (n>1) {
        Count k=xorshift32(state)%n;
        uint64_t tmp=v[--n];
        v[n]=v[k];
        v[k]=tmp;
    }
}

/* A permutation can leave and revisit a window many times. Count distinct
 * demanded pages and spatially adjacent full windows independently of order. */
static Json *coverage(const uint64_t *indices,Count reads,Count pages,Count width)
{
    require(width>0,"invalid dense coverage width");
    Count complete=pages/width,full=0,pairs=0;
    g_autofree uint32_t *hits=g_new0(uint32_t,complete);
    for (Count i=0;i<reads;i++) {
        Count w=indices[i]/width;
        if (w<complete) hits[w]++;
    }
    for (Count i=0;i<complete;i++) if (hits[i]==width) {
        full++;
        if (i && hits[i-1]==width) pairs++;
    }
    return json_pack("{s:I,s:I,s:I,s:I,s:I}","window_pages",width,"minimum_touches",width,
                     "complete_windows",complete,"dense_windows",full,"adjacent_pairs",pairs);
}

static Json *sequence(const Json *job,Count pages,const Json *native,const char *path)
{
    DenseLayout l=layout(job,pages);
    require(pages>0 && (json_is_null(native) || (json_is_integer(native) && json_integer_value(native)>0)),
            "invalid dense file or host window");
    uint32_t state=integer(job,"seed");
    /* Changing visit order must not change starts, or vice versa. */
    uint32_t positions=state*UINT32_C(0x9e3779b9);
    g_autofree uint64_t *order=g_new(uint64_t,pages);
    uint64_t sizes[G_N_ELEMENTS(l.lengths)],hash=ORDER_FINGERPRINT_INITIAL;
    Count counts[G_N_ELEMENTS(l.lengths)]={0},reads=0,sum=0,up=0,down=0,splits=0;
    for (Count j=0;j<l.nlengths;j++) sizes[j]=j;
    Count previous_end=-1,half_cut=-1;
    /* With exactly two slots, a right-then-left transition joins two
     * runs. Draw the switch point once so an early right draw cannot
     * force almost the whole file into the same slot. */
    if (l.placement==RUN_ALIGNED && !l.variable && l.lengths[0]==l.stride/2)
        half_cut=xorshift32(&positions)%(l.regions+1);
    for (Count r=0;r<l.regions;r++) {
        if (l.variable && !(r%l.nlengths)) shuffle(sizes,l.nlengths,&state);
        Count id=sizes[r%l.nlengths],n=l.lengths[id];
        Count start=r*l.stride;
        if (half_cut>=0) {
            if (r>=half_cut) start+=n;
        } else if (l.placement==RUN_ALIGNED) {
            /* Include the last legal slot. Omit slot zero only when it
             * would join this run to the end of the preceding region. */
            Count first=previous_end==start ? 1 : 0;
            Count slots=l.stride/n-first;
            start+=n*(first+xorshift32(&positions)%slots);
        } else if (l.placement==FIXED_GRID) {
            /* Reserve a full gap at the end. Each phase modulo n occurs
             * equally often in the set of allowed starts. */
            Count slots=(l.stride-n)/START_GRID;
            start+=START_GRID*(xorshift32(&positions)%slots);
        }
        previous_end=start+n;
        splits+=start%n!=0;
        counts[id]++;
        for (Count j=0;j<n;j++) {
            Count p=start+j;
            order[reads+j]=l.backward ? pages-1-p : p;
        }
        if (l.shuffled) shuffle(order+reads,n,&state);
        reads+=n;
    }
    for (Count i=0;i<reads;i++) {
        hash=order_fingerprint_add(hash,order[i]);
        sum+=1+order[i]%251;
        if (i && order[i]==order[i-1]+1) up++;
        if (i && order[i]+1==order[i-1]) down++;
    }
    if (path) {
        g_autoptr(GError) error=NULL;
        if (!g_file_set_contents(path,(char *)order,reads*sizeof(*order),&error))
            fail("write dense page list: %s",error->message);
    }
    Json *hist=json_object();
    for (Count i=0;i<l.nlengths;i++) {
        char key[32];
        snprintf(key,sizeof(key),"%" JSON_INTEGER_FORMAT,l.lengths[i]);
        put(hist,key,json_integer(counts[i]));
    }
    Json *demand=json_pack("{s:I,s:I,s:o,s:I,s:I,s:o}","expected_reads",reads,"expected_checksum",sum,
                           "regions_by_length",hist,"ascending_steps",up,"descending_steps",down,
                           "order_fingerprint",json_sprintf("%016" PRIx64,hash));
    if (l.placement!=AT_ZERO) {
        if (l.placement==RUN_ALIGNED) put(demand,"start_alignment",json_string("run_length"));
        else put(demand,"start_alignment_pages",json_integer(START_GRID));
        put(demand,"runs_split_at_own_width",json_integer(splits));
    }
    Json *ref=coverage(order,reads,pages,integer(job,"reference_window_pages"));
    Json *host=json_is_null(native) ? json_null() : coverage(order,reads,pages,json_integer_value(native));
    return json_pack("{s:O,s:O,s:o,s:s,s:s,s:o,s:o}","job",job,"native_window_pages",native,"demand",demand,
                     "access_order",string(job,"dense_pattern"),"pair_basis","file_order","reference",ref,"native",host);
}

Json *prepare_dense_windows(Case *c,const Json *job,Count pages)
{
    g_autofree char *path=g_build_filename(c->work,"page-list",NULL);
    return sequence(job,pages,get(c->plan,"native_window_pages"),path);
}

void check_dense_windows(const Json *scan,const Json *shape)
{
    Json *job=get(shape,"job"),*demand=get(shape,"demand");
    Count pages=integer(scan,"file_pages"),size=integer(scan,"base_page_bytes"),reads=integer(scan,"reads");
    require(size>=1024 && pages>0 && pages<=G_MAXINT64/size && pages*size==integer(job,"file_bytes"),
            "invalid dense file size");
    g_autoptr(Json) expected=sequence(job,pages,get(shape,"native_window_pages"),NULL);
    require(json_equal(expected,shape) && integer(scan,"base_page_phase")==0 &&
            reads==integer(demand,"expected_reads") && integer(scan,"checksum")==integer(demand,"expected_checksum") &&
            !strcmp(string(scan,"order_fingerprint"),string(demand,"order_fingerprint")),
            "dense layout, page order, alignment or checksum changed");
    if (!strcmp(string(job,"generator"),"numpy_tile_column"))
        require(*string(scan,"numpy_version") && integer(scan,"verified_stripes")==reads &&
                integer(scan,"pixel_bytes")==reads*size,"incomplete dense NumPy gather");
}
