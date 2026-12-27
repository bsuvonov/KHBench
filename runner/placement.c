#include "hb.h"
#include "order_fingerprint.h"

/* Custom orders use row-relative page numbers, including the starting offset. */
static Count *explicit_order(const char *text,Count start,Count length)
{
    if (!strchr(text,',')) return NULL;
    g_auto(GStrv) items=g_strsplit(text,",",-1);
    require((Count)g_strv_length(items)==length,"page_order must cover every page of the region once");
    Count *order=g_new(Count,length);
    g_autofree bool *seen=g_new0(bool,length);
    for (Count j=0;j<length;j++) {
        char *end;
        errno=0;
        Count index=g_ascii_strtoll(items[j],&end,10);
        require(!errno && end!=items[j] && !*end && index>=start && index<start+length && !seen[index-start],
                "page_order must be a permutation of the row-relative page indices");
        order[j]=index;
        seen[index-start]=true;
    }
    return order;
}

/* Both readers consume the same page numbers. Generate them outside the timer,
 * then reconstruct the order from the archived parameters during replay. */
static void check_shape(const Json *job,Count width,Count page,bool replay)
{
    Count stride=integer(job,"stride_pages"),table=page/8;
    const char *order=string(job,"page_order"),*reader=string(job,"generator");
    const char *mode=json_string_value(get(job,"target_offset_pages"));
    bool current=json_object_get(job,"placement_version")!=NULL;
    if (current) {
        Count version=integer(job,"placement_version");
        require(version==2 || version==3,"unsupported placement version");
    }
    bool variable=!g_strcmp0(json_string_value(get(job,"pages_per_region")),current ? "random" : "variable");
    Count start=mode ? 0 : integer(job,"target_offset_pages");
    Count length=variable ? width : integer(job,"pages_per_region");
    if (mode || variable) {
        require(mode && (!strcmp(mode,"random") || !strcmp(mode,"aligned")) && !strchr(order,','),
                "sampled placement needs random or aligned offsets and a named page order");
        require(width<=table/2,"both placement windows must fit in one page table");
    }
    require(!strcmp(reader,"mmap_workload") || !strcmp(reader,"numpy_tile_column"),
            "unknown placement reader");
    require(width>=2 && width<=table && !(width&(width-1)) && table%width==0 &&
            stride>=2*width && stride%width==0 && (table%stride==0 || stride%table==0) &&
            start>=0 && length>=2 && length<=width && start<=stride-length &&
            start/table==(start+length-1)/table,"placement must fit one window and one page table within each separated row");
    Count seed=integer(job,"seed");
    require(seed>=0 && ((!mode && strcmp(order,"shuffled")) || (seed>0 && seed<=UINT32_MAX)),
            "sampled or shuffled placement needs a nonzero 32-bit seed");
    g_autofree Count *custom=explicit_order(order,start,length);
    require(custom || !strcmp(order,"forward") || !strcmp(order,"reverse") || !strcmp(order,"alternating") ||
            !strcmp(order,"shuffled") || (replay && !strcmp(order,"center_first")),"unknown placement page_order");
}

void resolve_placement(Case *c,Json *job)
{
    Json *mapping=get(c->plan,"mapping");
    if (!json_object_get(mapping,"placement_window_pages") && !json_object_get(job,"page_order")) return;
    require(!json_object_get(mapping,"tile_column") && !json_object_get(job,"reference_window_pages") &&
            !strcmp(string(job,"access_order"),"sequential"),"placement requires independent regions in row order");
    require(!json_object_get(job,"sparse_pattern") && !json_object_get(job,"dense_pattern") &&
            !json_object_get(job,"pte_layout") && !json_object_get(job,"tile_pattern"),
            "placement cannot combine with another mapping pattern");
    check_shape(job,integer(mapping,"placement_window_pages"),c->page,false);
}

typedef struct { Count start, length; } Span;

/* The original sampled study drew balanced decks without replacement. */
static Span *legacy_spans(const Json *job,Count rows,Count width)
{
    /* Keep geometry and page permutations on distinct nonzero PRNG streams. */
    uint32_t state=(uint32_t)integer(job,"seed")*UINT32_C(0x9e3779b1);
    bool aligned=!strcmp(string(job,"target_offset_pages"),"aligned");
    bool variable=json_is_string(get(job,"pages_per_region"));
    Count first=variable ? 2 : integer(job,"pages_per_region");
    Count last=variable ? width : first;
    Span *spans=g_new(Span,rows);
    g_autofree Count *left=g_new(Count,width);
    Count n=0,sizes=last-first+1;
    for (Count length=first; length<=last; length++) {
        Count stop=(rows*(length-first+1)+sizes/2)/sizes;
        while (n<stop) {
            /* Draw 1..length-1 without replacement, also for a partial deck. */
            for (Count j=0;j<length-1;j++) left[j]=j+1;
            for (Count j=length-1;j && n<stop;j--) {
                Count k=xorshift32(&state)%j;
                spans[n++]=(Span){aligned ? width : width-left[k],length};
                left[k]=left[j-1];
            }
        }
    }
    for (Count j=rows;j>1;j--) {
        Count k=xorshift32(&state)%j;
        Span tmp=spans[j-1];
        spans[j-1]=spans[k];
        spans[k]=tmp;
    }
    return spans;
}

/* xorshift32 produces 1..UINT32_MAX. Reject the incomplete last interval. */
static Count draw(uint32_t *state,Count choices)
{
    uint32_t limit=UINT32_MAX-UINT32_MAX%choices,x;
    do { x=xorshift32(state); } while (x>limit);
    return (x-1)%choices;
}

/* Independent draws with replacement. Separate streams keep the geometry
 * unchanged when the page order changes, including on the aligned control. */
static Span *sample_spans(const Json *job,Count rows,Count width)
{
    if (!json_object_get(job,"placement_version")) return legacy_spans(job,rows,width);
    uint32_t seed=(uint32_t)integer(job,"seed");
    uint32_t lengths=seed*UINT32_C(0x85ebca6b), offsets=seed*UINT32_C(0x9e3779b1);
    bool aligned=!strcmp(string(job,"target_offset_pages"),"aligned");
    Count fixed=json_integer_value(get(job,"pages_per_region"));
    Span *spans=g_new(Span,rows);
    for (Count i=0;i<rows;i++) {
        Count length=fixed ? fixed : 2+draw(&lengths,width-1);
        Count start=aligned ? width : width-length+1+draw(&offsets,length-1);
        spans[i]=(Span){start,length};
    }
    return spans;
}

static Json *histogram(const Count *counts,Count n)
{
    Json *values=json_array();
    for (Count i=0;i<n;i++) json_array_append_new(values,json_integer(counts[i]));
    return values;
}

static Json *page_list(const Json *job,Count pages,Count width,uint64_t *out)
{
    Count stride=integer(job,"stride_pages"),rows=pages/stride;
    bool sampled=json_is_string(get(job,"target_offset_pages"));
    g_autofree Span *spans=sampled ? sample_spans(job,rows,width) : NULL;
    Span fixed={json_integer_value(get(job,"target_offset_pages")),json_integer_value(get(job,"pages_per_region"))};
    const char *order=string(job,"page_order");
    /* Reconstruct retired walks only when verifying a recorded page sequence. */
    bool legacy_center=!out && !strcmp(order,"center_first");
    uint64_t hash=ORDER_FINGERPRINT_INITIAL,relative=ORDER_FINGERPRINT_INITIAL;
    uint32_t state=(uint32_t)integer(job,"seed");
    g_autofree Count *custom=explicit_order(order,fixed.start,fixed.length);
    g_autofree uint64_t *row=g_new(uint64_t,width);
    g_autofree Count *lengths=sampled ? g_new0(Count,width+1) : NULL;
    g_autofree Count *offsets=sampled ? g_new0(Count,width) : NULL;
    Count reads=0,sum=0,splits=0;
    for (Count i=0;i<rows;i++) {
        Span span=sampled ? spans[i] : fixed;
        Count start=span.start,length=span.length;
        if (sampled) {
            lengths[length]++;
            offsets[start%width]++;
            relative=order_fingerprint_add(relative,length);
        }
        splits+=start%width+length>width;
        reads+=length;
        bool reverse=!strcmp(order,"reverse") || (!strcmp(order,"alternating") && i%2);
        for (Count j=0;j<length;j++)
            row[j]=i*stride+(custom ? custom[j] : start+(reverse ? length-1-j : j));
        if (legacy_center && json_integer_value(json_object_get(job,"placement_version"))==2) {
            /* Version 2 archives walked from the center outward. */
            Count mid=length/2;
            for (Count j=0;j<length;j++)
                row[j]=i*stride+start+mid+(j%2 ? -(j+1)/2 : j/2);
        } else if (legacy_center) {
            /* Upper middle first, then both ends inward. Skip the page already read. */
            Count mid=length/2, k=0;
            row[k++]=i*stride+start+mid;
            for (Count j=0;j<length;j++) {
                Count p=j%2 ? length-1-j/2 : j/2;
                if (p!=mid) row[k++]=i*stride+start+p;
            }
        } else if (!strcmp(order,"shuffled")) {
            for (Count j=length-1;j>0;j--) {
                Count k=xorshift32(&state)%(j+1);
                uint64_t tmp=row[j];
                row[j]=row[k];
                row[k]=tmp;
            }
        }
        for (Count j=0;j<length;j++) {
            hash=order_fingerprint_add(hash,row[j]);
            if (sampled) relative=order_fingerprint_add(relative,row[j]-i*stride-start);
            sum+=1+row[j]%251;
            if (out) *out++=row[j];
        }
    }
    char fingerprint[17],order_id[17];
    snprintf(fingerprint,sizeof(fingerprint),"%016" PRIx64,hash);
    Json *demand=json_pack("{s:I,s:I,s:I,s:s}","expected_reads",reads,"expected_checksum",sum,
                           "split_regions",splits,"order_fingerprint",fingerprint);
    if (sampled) {
        snprintf(order_id,sizeof(order_id),"%016" PRIx64,relative);
        put(demand,"relative_order_fingerprint",json_string(order_id));
        put(demand,"length_counts",histogram(lengths,width+1));
        put(demand,"offset_counts",histogram(offsets,width));
    }
    return demand;
}

Json *prepare_placement(Case *c,const Json *job,Count pages)
{
    Count width=integer(get(c->plan,"mapping"),"placement_window_pages");
    Count capacity=pages/integer(job,"stride_pages")*width;
    g_autofree uint64_t *list=g_new(uint64_t,capacity);
    g_autoptr(Json) demand=page_list(job,pages,width,list);
    Count count=integer(demand,"expected_reads");
    g_autofree char *path=g_build_filename(c->work,"page-list",NULL);
    g_autoptr(GError) error=NULL;
    if (!g_file_set_contents(path,(char *)list,count*sizeof(*list),&error))
        fail("write placement page list: %s",error->message);
    return json_is_string(get(job,"target_offset_pages")) ? g_steal_pointer(&demand) : NULL;
}

void qualify_placement(Json *r,const Json *scan,const Json *shape,const char *status)
{
    Count pages=integer(scan,"file_pages"),page=integer(scan,"base_page_bytes"),reads=integer(scan,"reads");
    Count width=integer(shape,"window_pages"),stride=integer(shape,"stride_pages");
    check_shape(shape,width,page,true);
    Count rows=pages/stride;
    require(rows>0 && pages%stride==0 && integer(shape,"base_page_phase")==0,"invalid placement footprint");
    g_autoptr(Json) demand=page_list(shape,pages,width,NULL);
    require(reads==integer(demand,"expected_reads") && integer(scan,"checksum")==integer(demand,"expected_checksum"),
            "invalid placement read count or checksum");
    require(!strcmp(string(demand,"order_fingerprint"),string(scan,"order_fingerprint")),"placement page order changed");
    if (json_is_string(get(shape,"target_offset_pages"))) {
        require(json_equal(get(scan,"placement_demand"),demand),"placement demand changed");
        json_object_set(r,"placement_demand",demand);
    } else require(!json_object_get(scan,"placement_demand"),"unexpected placement demand");
    if (!strcmp(string(shape,"generator"),"numpy_tile_column")) {
        require(*string(scan,"numpy_version") && integer(scan,"pixel_bytes")==reads*page &&
                integer(scan,"verified_stripes")==reads,"incomplete NumPy stripe gather");
        json_object_set(r,"numpy_version",get(scan,"numpy_version"));
        json_object_set(r,"pixel_bytes",get(scan,"pixel_bytes"));
    }
    Count faults=integer(scan,"minor_faults"),mapped=integer(scan,"rss_kib")/(page/1024);
    Count splits=integer(demand,"split_regions");
    Count expected=(rows+splits)*width;
    Json *native=get(shape,"native_window_pages");
    require(json_is_null(native) || (json_is_integer(native) && json_integer_value(native)>0),"invalid native window");
    put(r,"regions",json_integer(rows));
    put(r,"reference_split_regions",json_integer(splits));
    put(r,"minor_faults_per_region",json_real((double)faults/rows));
    put(r,"mapped_pages_per_region",json_real((double)mapped/rows));
    Qualification q={-1,-1};
    bool control=!g_strcmp0(json_string_value(get(shape,"target_offset_pages")),"aligned");
    if (control) put(r,"aligned_control_matched",json_null());
    if (!strcmp(status,"eligible_order_0")) {
        Count inside=integer(get(scan,"folio_observation"),"reference_present");
        require(inside>=0 && inside<=MIN(expected,mapped) && inside>=reads,"invalid placement PTE population");
        if (mapped>faults) q.observed=1;
        if (rows>=3 && json_integer_value(native)==width) {
            q.qualified=splits==rows && inside==expected && mapped==expected && faults==2*rows;
            if (control) put(r,"aligned_control_matched",json_boolean(!splits && inside==expected &&
                                                                      mapped==expected && faults==rows));
        }
    }
    if (q.observed>0) put(r,"heuristic_exercised",json_true());
    record_qualification(r,q);
}
