#include "hb.h"
#include "order_fingerprint.h"

static void shuffle(Count *pages, Count count, uint32_t *state)
{
    for (Count end=count-1; end>0; end--) {
        Count j=xorshift32(state)%(end+1);
        Count tmp=pages[end];
        pages[end]=pages[j];
        pages[j]=tmp;
    }
}

static Count densities(const Json *job, Count tile, Count *lengths)
{
    const char *value=json_string_value(json_object_get(job,"window_densities"));
    if (strcmp(string(job,"tile_pattern"),"variable_density")) {
        require(!json_object_get(job,"window_densities"),"densities require variable-density tiles");
        lengths[0]=tile;
        return 1;
    }
    require(value!=NULL,"variable-density tiles need window_densities");
    g_auto(GStrv) parts=g_strsplit(value,",",-1);
    Count count=g_strv_length(parts);
    require(count>=2 && count<=tile,"need at least two tile densities");
    for (Count i=0; i<count; i++) {
        char *end;
        Count length=g_ascii_strtoll(parts[i],&end,10);
        require(end!=parts[i] && !*end && length>0 && length<=tile && (!i || length>lengths[i-1]),
                "tile densities must increase and fit within one tile");
        lengths[i]=length;
    }
    require(lengths[count-1]==tile,"variable density must include full tiles");
    return count;
}

/* Freeze the workload before rounding the fixture to complete rows. A numeric
 * width lets a comparison reuse the original geometry with a different policy. */
bool resolve_tile_geometry(Case *c, Json *job, Count budget, Json *reasons)
{
    if (!json_is_true(json_object_get(get(c->plan,"mapping"),"tile_column"))) {
        require(!json_object_get(job,"stride_tiles"),"stride_tiles requires a tile column");
        return true;
    }
    bool native=!g_strcmp0(json_string_value(get(job,"pages_per_region")),"native");
    Count tile=native ? c->native : integer(job,"pages_per_region");
    if (native && tile<2) {
        add(reasons,json_string(tile ? "fault-around is disabled at one page" :
            "native fault-around width unavailable, supply the baseline with --pages-per-region"));
        return false;
    }
    require(tile>=2 && tile<=c->page/8 && !(tile&(tile-1)),
            "tile width must be a power of two within one PTE table");
    put(job,"pages_per_region",json_integer(tile));
    if (!json_object_get(job,"stride_pages")) {
        Count tiles=integer(job,"stride_tiles");
        require(tiles>=2 && tiles<=G_MAXINT64/tile,"invalid stride_tiles");
        put(job,"stride_pages",json_integer(tiles*tile));
    }
    json_object_del(job,"stride_tiles");
    Count stride=integer(job,"stride_pages");
    require(stride>0 && stride<=G_MAXINT64/c->page,"invalid tile stride");
    Count rows=3;
    if (json_object_get(job,"tile_pattern")) {
        if (!g_strcmp0(json_string_value(json_object_get(job,"window_densities")),"quarters")) {
            /* At width two, only two distinct nonempty lengths exist. */
            put(job,"window_densities",tile==2 ? json_string("1,2") :
                json_sprintf("%u,%u,%u,%u",(unsigned)tile/4,(unsigned)tile/2,
                             3*(unsigned)tile/4,(unsigned)tile));
        }
        g_autofree Count *lengths=g_new(Count,tile);
        Count count=densities(job,tile,lengths);
        rows=MAX(rows,count);
    }
    put(c->plan,"tile_geometry",json_pack("{s:s,s:I,s:I}","source",native ? "native" : "explicit",
        "tile_pages",tile,"row_pages",stride));
    if (fraction(budget,job,"file_size_fraction",stride*c->page)/c->page/stride<rows) {
        add(reasons,json_string("tile budget needs three complete rows and at least one per density"));
        return false;
    }
    return true;
}

static void check_tiles(const Json *job, Count page, Count pages)
{
    const char *pattern=string(job,"tile_pattern"), *reader=string(job,"generator");
    bool irregular=!strcmp(pattern,"irregular_tiles");
    Count tile=integer(job,"pages_per_region"), stride=integer(job,"stride_pages");
    Count offset=integer(job,"target_offset_pages"), seed=integer(job,"seed");
    require(!strcmp(pattern,"reverse_tile") || !strcmp(pattern,"shuffled_tile") ||
            irregular || !strcmp(pattern,"variable_density"),"unknown tile pattern");
    require(!strcmp(reader,"mmap_workload") || !strcmp(reader,"numpy_tile_column"),"unknown tile reader");
    require(page>=1024 && page<=65536 && tile>=2 && tile<=page/8 &&
            !(tile&(tile-1)) && stride>=2*tile && !(stride%tile) &&
            offset>=0 && offset<=stride-tile && !(offset%tile) &&
            (!irregular || (!offset && stride>=3*tile)) &&
            seed>0 && seed<=UINT32_MAX && !strcmp(string(job,"access_order"),"sequential"),
            "tile patterns require aligned tiles within separated rows and a nonzero 32-bit seed");
    g_autofree Count *lengths=g_new(Count,tile);
    Count count=densities(job,tile,lengths);
    require(!pages || (!(pages%stride) && pages/stride>=MAX(3,count)),
            "tile file needs complete rows and at least one row per density");
}

void resolve_normal_tiles(Case *c, const Json *job)
{
    if (!json_object_get(job,"tile_pattern")) return;
    require(json_is_true(json_object_get(get(c->plan,"mapping"),"tile_column")) &&
            !json_object_get(job,"page_order") && !json_object_get(job,"sparse_pattern") &&
            !json_object_get(job,"dense_pattern") && !json_object_get(job,"pte_layout"),
            "tile pattern requires an independent tile column");
    check_tiles(job,c->page,integer(job,"file_bytes")/c->page);
}

static Json *sequence(const Json *job, Count page, Count pages, const char *path)
{
    check_tiles(job,page,pages);
    const char *pattern=string(job,"tile_pattern");
    Count tile=integer(job,"pages_per_region"), stride=integer(job,"stride_pages");
    Count offset=integer(job,"target_offset_pages"), rows=pages/stride;
    g_autofree Count *lengths=g_new(Count,tile);
    Count count=densities(job,tile,lengths);
    g_autofree Count *indices=g_new(Count,tile);
    g_autofree uint64_t *order=path ? g_new(uint64_t,rows*tile) : NULL;
    uint32_t state=(uint32_t)integer(job,"seed");
    uint64_t hash=ORDER_FINGERPRINT_INITIAL;
    Count reads=0,sum=0;
    for (Count row=0; row<rows; row++) {
        if (count>1 && row%count==0) shuffle(lengths,count,&state);
        Count length=lengths[row%count];
        Count first=row*stride+offset;
        if (!strcmp(pattern,"irregular_tiles")) first+=tile*(xorshift32(&state)%(stride/tile-1));
        if (count>1) first+=xorshift32(&state)%(tile-length+1);
        bool reverse=!strcmp(pattern,"reverse_tile");
        for (Count j=0; j<length; j++) indices[j]=first+(reverse ? length-1-j : j);
        if (!strcmp(pattern,"shuffled_tile")) shuffle(indices,length,&state);
        for (Count j=0; j<length; j++) {
            if (order) order[reads]=(uint64_t)indices[j];
            hash=order_fingerprint_add(hash,indices[j]);
            sum+=1+indices[j]%251;
            reads++;
        }
    }
    if (path) {
        g_autoptr(GError) error=NULL;
        if (!g_file_set_contents(path,(const char *)order,reads*sizeof(*order),&error))
            fail("write tile page list: %s",error->message);
    }
    return json_pack("{s:I,s:I,s:I,s:s,s:O,s:I,s:I,s:o}","row_pages",stride,"tile_pages",tile,
                     "offset_pages",offset,"reader",string(job,"generator"),"job",job,
                     "expected_reads",reads,"expected_checksum",sum,
                     "order_fingerprint",json_sprintf("%016" PRIx64,hash));
}

Json *prepare_normal_tiles(Case *c, const Json *job, Count pages)
{
    g_autofree char *path=g_build_filename(c->work,"page-list",NULL);
    return sequence(job,c->page,pages,path);
}

void check_normal_tiles(const Json *scan, const Json *shape)
{
    Count pages=integer(scan,"file_pages"), page=integer(scan,"base_page_bytes");
    g_autoptr(Json) expected=sequence(get(shape,"job"),page,pages,NULL);
    require(json_equal(shape,expected) && integer(scan,"base_page_phase")==0 &&
            integer(scan,"reads")==integer(shape,"expected_reads") &&
            integer(scan,"checksum")==integer(shape,"expected_checksum") &&
            !strcmp(string(scan,"order_fingerprint"),string(shape,"order_fingerprint")),
            "tile layout, page order, alignment or checksum changed");
    if (!strcmp(string(shape,"reader"),"numpy_tile_column"))
        require(integer(scan,"verified_stripes")==integer(scan,"reads"),"incomplete tile gather");
}
