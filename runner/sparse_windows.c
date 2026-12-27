#include "hb.h"
#include "order_fingerprint.h"

typedef struct {
    Count width, stride, offset, length, count;
    bool sample_windows, dispersed, random_offsets, variable;
} Layout;

typedef struct { Count first, touches; } Group;

/* Offsets and densities are increasing lists. A gap separates dispersed pages. */
static Layout layout(const Json *job,Count page,Count *values)
{
    const char *pattern=string(job,"sparse_pattern");
    bool irregular=!strcmp(pattern,"irregular");
    bool cluster=!strcmp(pattern,"clustered");
    const char *offset=json_string_value(json_object_get(job,"target_offset_pages"));
    Layout l={.width=integer(job,"sparse_window_pages"),.stride=integer(job,"stride_pages"),
              .dispersed=!strcmp(pattern,"dispersed_intra_window"),.variable=!strcmp(pattern,"variable_density")};
    l.sample_windows=irregular || ((cluster || l.variable) && !g_strcmp0(offset,"random"));
    l.random_offsets=l.dispersed && json_is_integer(json_object_get(job,"window_offsets"));
    Count seed=integer(job,"seed");
    const char *order=string(job,"access_order"),*reader=string(job,"generator");
    require(irregular || l.dispersed || l.variable || cluster,"unknown sparse pattern");
    require((!strcmp(reader,"mmap_workload") || !strcmp(reader,"numpy_tile_column")) &&
            (!strcmp(order,"sequential") || !strcmp(order,"shuffled")) && seed>0 && seed<=UINT32_MAX,
            "invalid sparse reader, order or nonzero 32-bit seed");
    require(l.width>=2 && l.width<=page/8 && !(l.width&(l.width-1)) && !(page/8%l.width) &&
            l.stride>=l.width && !(l.stride%l.width) && (!l.sample_windows || l.stride/l.width>2),
            "sparse stride must contain whole reference windows, at least three for sampled windows");
    require(!!json_object_get(job,"target_offset_pages")==(cluster || l.variable) &&
            !!json_object_get(job,"pages_per_region")==cluster &&
            !!json_object_get(job,"window_offsets")==l.dispersed &&
            !!json_object_get(job,"window_densities")==l.variable,
            "incompatible sparse pattern parameters");
    if ((cluster || l.variable) && !l.sample_windows) l.offset=integer(job,"target_offset_pages");
    if (cluster) l.length=integer(job,"pages_per_region");
    else if (l.random_offsets) {
        l.length=integer(job,"window_offsets");
        require(l.length>=2 && l.length<=l.width/2,"dispersed pages need at least two nonadjacent offsets");
    }
    else if (l.dispersed || l.variable) {
        g_auto(GStrv) items=g_strsplit(string(job,l.dispersed ? "window_offsets" : "window_densities"),",",-1);
        l.count=g_strv_length(items);
        require(l.count>=2 && l.count<=l.width,"expected at least two distinct offsets or densities");
        Count previous=l.dispersed ? -2 : 0;
        for (Count j=0;j<l.count;j++) {
            char *end;
            Count n=g_ascii_strtoll(items[j],&end,10);
            require(end!=items[j] && !*end && n<l.width && n>=previous+(l.dispersed ? 2 : 1),
                    "offsets must be separated and densities positive, increasing and below the window width");
            if (values) values[j]=n;
            previous=n;
        }
        l.length=l.dispersed ? l.count : previous;
    } else l.length=1;
    require(l.offset>=0 && l.length>=(cluster ? 2 : 1) && l.length<l.width && l.offset<=l.width-l.length,
            "sparse demand must fit within one reference window and leave unused pages");
    return l;
}

static Count group_count(Layout l,Count pages)
{
    Count n=pages/l.stride;
    require(pages<=UINT32_MAX && !(pages%l.stride) && n>=3 && (!l.variable || n>=l.count),
            "sparse file needs at least three complete groups, one per density and at most 2^32-1 pages");
    return n;
}

void resolve_sparse_windows(Case *c,const Json *job)
{
    if (!json_object_get(job,"sparse_pattern")) {
        require(!json_object_get(job,"sparse_window_pages") && !json_object_get(job,"window_offsets") &&
                (!json_object_get(job,"window_densities") || json_object_get(job,"tile_pattern")),
                "select a window pattern for these parameters");
        return;
    }
    Json *mapping=get(c->plan,"mapping");
    require(!json_object_get(job,"reference_window_pages") && !json_object_get(job,"page_order") &&
            !json_object_get(mapping,"placement_window_pages") && !json_object_get(mapping,"tile_column"),
            "conflicting sparse window settings");
    Layout l=layout(job,c->page,NULL);
    if (!strcmp(string(get(c->plan,"applicability"),"status"),"ready"))
        group_count(l,integer(job,"file_bytes")/c->page);
}

/* Build the list once before execution. Reconstruct it from the archived
 * parameters during replay, including the density of every visited window. */
static Json *sequence(const Json *job,Count page,Count pages,const char *path)
{
    require(page>=1024 && page<=65536 && pages>0 && pages<=G_MAXINT64/page &&
            integer(job,"file_bytes")==pages*page,"invalid sparse file size");
    g_autofree Count *values=g_new(Count,page/8);
    Layout l=layout(job,page,values);
    Count n=group_count(l,pages);
    uint32_t state=integer(job,"seed");
    g_autofree Group *groups=g_new(Group,n);
    g_autofree uint16_t *spread=l.random_offsets ? g_new(uint16_t,n*l.length) : NULL;
    /* Place groups in file order first. Changing visit order cannot change their locations. */
    for (Count j=0;j<n;j++) {
        if (l.variable && !(j%l.count)) {
            for (Count k=l.count-1;k>0;k--) {
                Count i=xorshift32(&state)%(k+1),tmp=values[i];
                values[i]=values[k];
                values[k]=tmp;
            }
        }
        groups[j]=(Group){j*l.stride+l.offset,l.variable ? values[j%l.count] : l.length};
        if (spread) {
            /* Leave a page between every two chosen offsets by adding the rank. */
            Count choices=l.width-l.length+1, k=0;
            for (Count i=0;i<choices && k<l.length;i++) {
                if (xorshift32(&state)%(choices-i)>=l.length-k) continue;
                spread[j*l.length+k]=i+k;
                k++;
            }
        }
    }
    if (l.sample_windows) {
        /* Sample n windows without replacement from W-n+1 positions. Adding
         * the rank to each sampled position leaves a gap of at least one window. */
        Count choices=pages/l.width-n+1, j=0;
        for (Count i=0;i<choices && j<n;i++) {
            if (xorshift32(&state)%(choices-i)>=n-j) continue;
            /* One draw per window keeps window IDs and shuffle order identical
             * across lengths. Starts need not align to the cluster length. */
            Count offset=xorshift32(&state)%(l.width-groups[j].touches+1);
            groups[j].first=(i+j)*l.width+offset;
            j++;
        }
    }
    if (!strcmp(string(job,"access_order"),"shuffled")) {
        for (Count k=n-1;k>0;k--) {
            Count i=xorshift32(&state)%(k+1);
            Group tmp=groups[i];
            groups[i]=groups[k];
            groups[k]=tmp;
        }
    }
    g_autofree uint64_t *out=path ? g_new(uint64_t,n*l.length) : NULL;
    g_autofree Count *counts=g_new0(Count,l.width);
    g_autofree Count *offset_counts=(spread || (l.sample_windows && l.length>1)) ? g_new0(Count,l.width) : NULL;
    uint64_t hash=ORDER_FINGERPRINT_INITIAL;
    Count sum=0,reads=0;
    for (Count i=0;i<n;i++) {
        counts[groups[i].touches]++;
        if (offset_counts && !spread) offset_counts[groups[i].first%l.width]++;
        for (Count j=0;j<groups[i].touches;j++) {
            Count offset=spread ? spread[groups[i].first/l.stride*l.length+j] : l.dispersed ? values[j] : j;
            if (spread) offset_counts[offset]++;
            Count p=groups[i].first+offset;
            if (out) out[reads]=p;
            hash=order_fingerprint_add(hash,p);
            sum+=1+p%251;
            reads++;
        }
    }
    if (path) {
        g_autoptr(GError) error=NULL;
        if (!g_file_set_contents(path,(char *)out,reads*sizeof(*out),&error))
            fail("write sparse page list: %s",error->message);
    }
    Json *histogram=json_object();
    for (Count i=1;i<l.width;i++) if (counts[i]) {
        char key[32];
        snprintf(key,sizeof(key),"%" JSON_INTEGER_FORMAT,i);
        put(histogram,key,json_integer(counts[i]));
    }
    Json *demand=json_pack("{s:I,s:I,s:I,s:o,s:o}","visited_windows",n,"expected_reads",reads,
                           "expected_checksum",sum,"windows_by_touches",histogram,
                           "order_fingerprint",json_sprintf("%016" PRIx64,hash));
    if (offset_counts) {
        Json *offsets=json_array();
        Count bins=(spread || l.variable) ? l.width : l.width-l.length+1;
        for (Count i=0;i<bins;i++) add(offsets,json_integer(offset_counts[i]));
        put(demand,spread ? "reads_by_offset" : "clusters_by_start_offset",offsets);
    }
    return demand;
}

Json *prepare_sparse_windows(Case *c,const Json *job,Count pages)
{
    g_autofree char *path=g_build_filename(c->work,"page-list",NULL);
    return json_pack("{s:O,s:O,s:o}","job",job,"native_window_pages",get(c->plan,"native_window_pages"),
                     "demand",sequence(job,c->page,pages,path));
}

void qualify_sparse_windows(Json *r,const Json *scan,const Json *shape,const char *status)
{
    Json *job=get(shape,"job"),*native=get(shape,"native_window_pages");
    Count pages=integer(scan,"file_pages"),page=integer(scan,"base_page_bytes"),reads=integer(scan,"reads");
    g_autoptr(Json) expected=sequence(job,page,pages,NULL);
    require(json_equal(expected,get(shape,"demand")) && integer(scan,"base_page_phase")==0 &&
            reads==integer(expected,"expected_reads") &&
            integer(scan,"checksum")==integer(expected,"expected_checksum") &&
            !strcmp(string(scan,"order_fingerprint"),string(expected,"order_fingerprint")),
            "sparse window footprint, order or checksum changed");
    if (!strcmp(string(job,"generator"),"numpy_tile_column")) {
        require(*string(scan,"numpy_version") && integer(scan,"pixel_bytes")==reads*page &&
                integer(scan,"verified_stripes")==reads,"incomplete NumPy stripe gather");
        json_object_set(r,"numpy_version",get(scan,"numpy_version"));
        json_object_set(r,"pixel_bytes",get(scan,"pixel_bytes"));
    }
    Count width=integer(job,"sparse_window_pages"),visits=integer(expected,"visited_windows");
    Count faults=integer(scan,"minor_faults"),mapped=integer(scan,"rss_kib")/(page/1024);
    put(r,"minor_faults_per_visited_window",json_real((double)faults/visits));
    put(r,"unused_mapped_pages",json_integer(mapped-reads));
    require(json_is_null(native) || (json_is_integer(native) && json_integer_value(native)>0),"invalid native window");
    Qualification q={-1,-1};
    if (!strcmp(status,"eligible_order_0")) {
        Count inside=integer(get(scan,"folio_observation"),"reference_present");
        require(inside>=reads && inside<=MIN(mapped,visits*width),"invalid sparse reference PTE population");
        if (mapped>faults) q.observed=1;
        if (json_integer_value(native)==width)
            q.qualified=inside==visits*width && mapped==inside && mapped>reads && mapped>faults;
    }
    if (q.observed>0) put(r,"heuristic_exercised",json_true());
    record_qualification(r,q);
}
