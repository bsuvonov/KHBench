#include "hb.h"
#include <fcntl.h>
#include <getopt.h>
#include <glob.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/utsname.h>

static void caught(int sig) { interrupted=sig; }

static void usage(FILE *out)
{
    fputs("Usage: khbench [OPTIONS] HEURISTIC [GROUP [CASE]]\n"
          "       khbench --summarize ROWS.jsonl\n\n"
          "  --list             List selected cases\n"
          "  --case-filter FIELD=VALUE  Match catalog labels (repeat for different fields)\n"
          "  --resolve-only     Save resolved YAML without running workloads\n"
          "  --build DIR        Generator and optional observer directory (default: KHBench/build)\n"
          "  --scratch DIR      Temporary workload filesystem (default: /var/tmp)\n"
          "  --config FILE      Overlay a personal YAML file on the selected case\n"
          "  --workload-scale S|M|L  Run one scale (default: all defined scales)\n"
          "  --folio-order N    Run one order (single_hole and contiguous_holes default to 0, 2, 4 and 6)\n"
          "  --workload-mode quick|standard|extended  do_fault_around: 4, 16 or reference passes\n"
          "  --workload NAME    Accept an older workload selector\n"
          "  --workload-passes N  Fixed do_fault_around passes per measurement (default: case scale)\n"
          "  --min-timed-ms N   Accumulate at least N ms per do_fault_around measurement\n"
          "  --repeat N         Override the case's repetition count (one unless specified in its YAML)\n"
          "  --output-dir DIR   New external directory (default: ../runs/<unique ID> beside KHBench)\n"
          "  --help             Show this help\n",out);
}

static int argument_error(const char *message)
{
    fprintf(stderr,"khbench: %s\n",message);
    return 2;
}

static bool identifier(const char *s)
{
    if (!s || !*s) return false;
    for (;*s;s++) if (!g_ascii_isalnum(*s) && *s!='_' && *s!='-') return false;
    return true;
}

static bool inside(const char *path,const char *dir)
{
    size_t n=strlen(dir);
    return !strncmp(path,dir,n) && (!path[n] || path[n]=='/');
}

/* Adding former_case to a shared base YAML would change the SHA-256 pinned
 * by its archived children. Translate only the identifier, before validation. */
static const char *renamed_case_id(const char *id)
{
    if (!g_strcmp0(id,"do_fault_around/dense_access/dense_window_crossing"))
        return "do_fault_around/dense_access/forward";
    if (!g_strcmp0(id,"do_fault_around/partial_cache_residency/contiguous_residency"))
        return "do_fault_around/partial_cache_residency/prefix_residency";
    if (!g_strcmp0(id,"do_fault_around/normal_tile_column/tile_column"))
        return "do_fault_around/normal/tile_column";
    return NULL;
}

static void normalize_base_case(Json *spec)
{
    const char *id=renamed_case_id(json_string_value(json_object_get(spec,"base_case")));
    if (id) put(spec,"base_case",json_string(id));
}

static GHashTable *find_cases(const char *catalog,const char *heuristic,const char *anomaly,const char *wanted,bool match_former_name)
{
    g_autoptr(GHashTable) files=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    g_autoptr(GString) prefix=g_string_new(NULL);
    /* Treat the checkout path literally, even when it contains glob characters. */
    for (const char *p=catalog; *p; p++) {
        if (strchr("\\[*?",*p)) g_string_append_c(prefix,'\\');
        g_string_append_c(prefix,*p);
    }
    const char *group=anomaly ? anomaly : "*", *case_name=wanted ? wanted : "*";
    g_string_append_printf(prefix,"/%s/%s",heuristic,match_former_name ? "*" : group);
    g_autofree char *flat=g_strconcat(prefix->str,".yaml",NULL);
    g_autofree char *nested=g_strdup_printf("%s/%s.yaml",prefix->str,match_former_name ? "*" : case_name);
    const char *patterns[]={flat,nested};
    for (size_t layout=0;layout<G_N_ELEMENTS(patterns);layout++) {
        bool is_flat=layout==0;
        glob_t hits={0};
        int rc=glob(patterns[layout],0,NULL,&hits);
        if (rc && rc!=GLOB_NOMATCH) {
            fprintf(stderr,"khbench: cannot search for case YAML at %s\n",patterns[layout]);
            globfree(&hits);
            return NULL;
        }
        for (size_t i=0;i<hits.gl_pathc;i++) {
            const char *source=hits.gl_pathv[i], *relative=source+strlen(catalog)+1;
            g_autofree char *id=g_strndup(relative,strlen(relative)-strlen(".yaml"));
            const char *name=strrchr(id,'/')+1;
            if (!identifier(name)) fail("invalid case filename: %s",source);
            g_autofree char *data=slurp(source);
            g_autoptr(Json) spec=parse_yaml(data,strlen(data));
            bool renamed_case=wanted && !g_strcmp0(wanted,json_string_value(json_object_get(spec,"former_case")));
            if (match_former_name && g_strcmp0(anomaly,json_string_value(json_object_get(spec,"former_anomaly")))) {
                if (is_flat) continue;
                g_autofree char *parent=g_path_get_dirname(source);
                g_autofree char *group_name=g_path_get_basename(parent);
                /* Folder-only normal-control renames keep existing case selectors usable. */
                bool normal_group=g_str_has_prefix(group_name,"normal_") &&
                                  !strcmp(group_name+strlen("normal_"),anomaly);
                if (!strcmp(heuristic,"do_fault_around") && !strcmp(group_name,"normal") &&
                    strcmp(name,"repeated_exec") && (!strcmp(anomaly,"normal_tile_column") ||
                                                    !strcmp(anomaly,"tile_column"))) normal_group=true;
                if (!normal_group && !(renamed_case && !strcmp(group_name,anomaly))) continue;
            }
            if (wanted && strcmp(wanted,name) && !renamed_case && !(is_flat && former_case_matches(spec,name,wanted))) continue;
            if (is_flat) {
                g_autofree char *nested_file=g_strdup_printf("%s/%s/%s.yaml",catalog,id,name);
                if (g_file_test(nested_file,G_FILE_TEST_IS_REGULAR))
                    fail("duplicate case %s in %s and %s",id,source,nested_file);
            }
            g_autofree char *alias_target=NULL;
            if (json_object_get(spec,"alias_of")) {
                /* An explicit old selector still works. Enumerating the
                 * heuristic runs the canonical case once. */
                if (!anomaly) continue;
                const char *group_name=string(spec,"alias_of");
                require(identifier(group_name),"invalid case alias");
                g_autofree char *yaml=g_strconcat(name,".yaml",NULL);
                alias_target=g_build_filename(catalog,heuristic,group_name,yaml,NULL);
                require(g_file_test(alias_target,G_FILE_TEST_IS_REGULAR),"missing canonical case YAML");
            }
            g_hash_table_insert(files,g_steal_pointer(&id),g_strdup(alias_target?alias_target:source));
        }
        globfree(&hits);
    }
    if (!g_hash_table_size(files)) {
        if (anomaly && wanted && !match_former_name) {
            g_autofree char *id=g_strjoin("/",heuristic,anomaly,wanted,NULL);
            const char *renamed=renamed_case_id(id);
            if (renamed) {
                g_auto(GStrv) parts=g_strsplit(renamed,"/",-1);
                return find_cases(catalog,parts[0],parts[1],parts[2],false);
            }
        }
        /* Both current layouts missed. Check the former names on the case definitions. */
        if (anomaly && !match_former_name) return find_cases(catalog,heuristic,anomaly,wanted,true);
        fprintf(stderr,"khbench: no case YAML matches %s/%s/%s.yaml or %s/%s/%s/%s.yaml\n",
                catalog,heuristic,group,catalog,heuristic,group,case_name);
        return NULL;
    }
    return g_steal_pointer(&files);
}

/* Preserve the exact base bytes pinned by an archived child. */
static char *read_case_base(const char *path,const char *ref,const Json *config,const char *input)
{
    char *raw=slurp(path);
    const char *pin=json_string_value(json_object_get(config,"base_case_sha256"));
    /* Reconstruct the pinned budgets used before the working-set change. */
    if (pin && !strcmp(ref,"do_fault_around/redundant_scanning/single_hole")) {
        g_auto(GStrv) budget=g_strsplit(raw,"min: 2MiB, max: 128MiB",2);
        g_autofree char *old_budget=g_strjoinv("min: 16MiB, max: 128MiB",budget);
        g_auto(GStrv) scales=g_strsplit(old_budget,"scales:\n",2);
        const char *tail=strstr(raw,"passes_by_scale:");
        if (scales[1] && tail) {
            g_autofree char *prior=g_strconcat(scales[0],"scales:\n"
                "  small: {resources: {memory_budget: {min: 128MiB, max: 128MiB}}}\n"
                "  medium: {resources: {memory_budget: {min: 256MiB, max: 256MiB}}}\n"
                "  large: {resources: {memory_budget: {min: 512MiB, max: 512MiB}}}\n",
                tail,NULL);
            /* Older children pinned single_hole before it declared an order sweep. */
            g_auto(GStrv) lines=g_strsplit(prior,"folio_orders: [0, 2, 4, 6]\n",2);
            g_autofree char *single=g_strjoinv("",lines);
            const char *versions[]={prior,single};
            for (size_t i=0;i<G_N_ELEMENTS(versions);i++) {
                g_autofree char *hash=sha256(versions[i],strlen(versions[i]));
                if (!strcmp(pin,hash)) {
                    g_free(raw);
                    return g_strdup(versions[i]);
                }
            }
        }
    }
    /* A saved NumPy case pins the original density and pass schedule.
     * Accept its archived sibling only for the same cache layout and hash. */
    if (pin && input && g_str_has_prefix(ref,"do_fault_around/partial_cache_residency/")) {
        g_autofree char *dir=g_path_get_dirname(input);
        g_autofree char *base=g_build_filename(dir,"base-case.yaml",NULL);
        if (g_file_test(base,G_FILE_TEST_IS_REGULAR)) {
            g_autofree char *saved=slurp(base);
            g_autofree char *hash=sha256(saved,strlen(saved));
            if (!strcmp(pin,hash)) {
                g_autoptr(Json) prior=parse_yaml(saved,strlen(saved)), current=parse_yaml(raw,strlen(raw));
                Json *cache=get(prior,"cache");
                if (!strcmp(string(cache,"layout"),"contiguous")) put(cache,"layout",json_string("prefix"));
                Json *versions[]={prior,current};
                for (size_t i=0;i<G_N_ELEMENTS(versions);i++) {
                    json_object_del(versions[i],"former_case");
                    json_object_del(versions[i],"passes_by_scale");
                    json_object_del(get(versions[i],"cache"),"resident_pages");
                    json_object_del(get(versions[i],"cache"),"profile_windows");
                }
                require(json_equal(prior,current),"wrong archived cache layout");
                g_free(raw);
                return g_steal_pointer(&saved);
            }
        }
    }
    /* Before randomized offsets, misaligned readers pinned fixed offsets. */
    if (!pin || strcmp(ref,"do_fault_around/misaligned_window/forward")) return raw;
    bool wide=!strcmp(pin,"61ac6d8d01f7d877f7494cea07b07a87d511ee8162ad0cc2cf1ff123680148dd");
    if (!wide && strcmp(pin,"d2944c48c61737332783e06e2a62ca0c995bae8e1de01bc96690446a311cc88e"))
        return raw;
    g_auto(GStrv) offsets=g_strsplit(raw,"target_offset_pages: random,",2);
    g_autofree char *fixed=g_strjoinv("target_offset_pages: 12,",offsets);
    g_auto(GStrv) parts=g_strsplit(fixed,"stride_pages: 64,",2);
    g_autofree char *prior=g_strjoinv(wide ? "stride_pages: 256," : "stride_pages: 64,",parts);
    g_autofree char *hash=sha256(prior,strlen(prior));
    if (strcmp(pin,hash)) return raw;
    g_free(raw);
    return g_steal_pointer(&prior);
}

static Json *case_plan(const Options *opt,const char *source,const char *data,const char *dir,const Json *config)
{
    g_autoptr(Json) plan=parse_yaml(data,strlen(data));
    const char *primary=json_string_value(json_object_get(plan,"default_workload"));
    if (opt->workload && g_strcmp0(opt->workload,primary)) {
        Json *variant=json_object_get(json_object_get(plan,"workload_variants"),opt->workload);
        if (!json_is_object(variant)) fail("case %s has no workload '%s'",source,opt->workload);
        Json *selected=json_copy(variant);
        Json *scales=json_object_get(plan,"scales");
        if (scales && !json_object_get(selected,"scales")) json_object_set(selected,"scales",scales);
        json_decref(plan);
        plan=selected;
        put(plan,"workload_variant",json_string(opt->workload));
    } else if (primary) {
        put(plan,"workload_variant",json_string(primary));
        json_object_del(plan,"workload_variants");
    }
    json_object_del(plan,"name"); /* Older inputs may contain an explicit case name. */
    if (!json_object_get(plan,"base_case")) return json_incref(plan);
    normalize_base_case(plan);
    const char *ref=string(plan,"base_case");
    g_auto(GStrv) parts=g_strsplit(ref,"/",-1);
    size_t count=g_strv_length(parts);
    require((count==2 || count==3) && identifier(parts[0]) && identifier(parts[1]) && (count==2 || identifier(parts[2])),
            "base_case must identify one testcase");
    g_autofree char *catalog=g_build_filename(opt->root,"testcases",NULL);
    g_autoptr(GHashTable) bases=find_cases(catalog,parts[0],parts[1],parts[2],false);
    if (!bases || g_hash_table_size(bases)!=1) fail("base_case '%s' must identify one testcase",ref);
    g_autoptr(GList) sources=g_hash_table_get_values(bases);
    g_autofree char *raw=read_case_base(sources->data,ref,config,opt->config_path), *hash=sha256(raw,strlen(raw));
    Json *merged=parse_yaml(raw,strlen(raw));
    json_object_del(merged,"name");
    json_object_del(merged,"former_anomaly"); /* A selector alias belongs to its own case. */
    json_object_del(merged,"former_case");
    json_object_del(merged,"folio_orders"); /* Each layout opts into its own order sweep. */
    require(!json_object_get(merged,"base_case"),"base_case must name the defining testcase");
    if (dir) {
        g_autofree char *copy=g_build_filename(dir,"base-case.yaml",NULL);
        write_text(copy,raw);
    }
    require(!json_object_update(merged,plan),"merge base case");
    put(merged,"base_case_sha256",json_string(hash));
    return merged;
}

static const Measurement *case_measurement(Json *plan)
{
    const Measurement *driver=measurement_by_name(string(plan,"measurement"));
    require(driver->run && driver->resolve,"this measurement is available only for replaying archived results");
    return driver;
}

/* A saved case or explicit order selects one run instead of the default sweep. */
static Json *folio_schedule(const Json *plan,const Json *config,const Json *args)
{
    Json *orders=json_object_get(plan,"folio_orders");
    if (!orders || json_object_get(args,"folio-order")) return NULL;
    Json *job=json_object_get(json_object_get(config,"workloads"),"sparse");
    if (json_object_get(job,"folio_order")) return NULL;
    const char *strict=json_string_value(json_object_get(args,"require-order-0"));
    g_autoptr(Json) override=strict ? parse_yaml(strict,strlen(strict)) : NULL;
    Json *mapping=json_object_get(config,"mapping");
    if (json_is_true(strict ? override : json_object_get(mapping,"require_order_0"))) return NULL;

    require(json_array_size(orders)>0,"folio_orders must be a nonempty list");
    unsigned seen=0;
    size_t i;
    Json *order;
    json_array_foreach(orders,i,order) {
        Count n=json_integer_value(order);
        require(json_is_integer(order) && n>=0 && n<=6 && !(seen & (1u<<n)),
                "folio_orders must contain distinct integers from 0 through 6");
        seen |= 1u<<n;
    }
    return orders;
}

static int run_one(Options *opt,const char *source,const char *id,Json *order)
{
    g_autofree char *suffix=order ? g_strdup_printf("order-%d",(int)json_integer_value(order)) : NULL;
    g_autofree char *dir=g_build_filename(opt->output,id,suffix,NULL);
    if (g_mkdir_with_parents(dir,0755)) fail("create %s: %s",dir,strerror(errno));
    g_autofree char *input=g_build_filename(dir,"case.yaml",NULL), *rows=g_build_filename(dir,"rows.jsonl",NULL);
    g_autofree char *data=slurp(source);
    write_text(input,data);
    FILE *stream=fopen(rows,"wxe");
    if (!stream) fail("create %s: %s",rows,strerror(errno));
    error_rows=stream;
    Case c={.opt=opt,.dir=dir,.rows=stream};
    g_autoptr(Json) config=NULL;
    if (opt->config_path) {
        g_autofree char *raw=slurp(opt->config_path), *copy=g_build_filename(dir,"user-config.yaml",NULL);
        write_text(copy,raw);
        config=parse_yaml(raw,strlen(raw));
        json_object_del(config,"name");
        normalize_base_case(config);
        if (!strcmp(id,"do_fault_around/normal/repeated_exec"))
            pin_repeated_exec_config(config,opt,raw);
    }
    c.plan=case_plan(opt,source,data,dir,config);
    /* Save the effective scalar order so replay selects just this run. */
    json_object_del(c.plan,"folio_orders");
    if (order) {
        Json *job=get(get(c.plan,"workloads"),"sparse");
        require(!json_object_set(job,"folio_order",order),"select folio order");
    }
    c.measurement=case_measurement(c.plan);
    default_mapping_sharing(&c,config);
    g_autoptr(Json) arguments=json_incref(opt->parameters);
    if (opt->mapping_sharing_sweep && !supports_mapping_sharing(c.measurement,c.plan)) {
        json_decref(arguments);
        arguments=json_copy(opt->parameters);
        json_object_del(arguments,"mapping-sharing");
    }
    bool fault=g_str_has_prefix(id,"do_fault_around/");
    bool scan=fault && !g_str_has_prefix(id,"do_fault_around/applications/");
    g_autoptr(Json) profile=NULL, reference=NULL;
    const char *origin="catalog";
    if (scan) {
        /* Keep the page sequence of pre-versioned saved inputs. A partial
         * user overlay, including a numeric offset, uses today's generator. */
        Json *job=json_object_get(json_object_get(c.plan,"workloads"),"sparse");
        Json *saved=json_object_get(json_object_get(config,"workloads"),"sparse");
        if (json_object_get(job,"page_order") &&
            !(json_object_get(config,"measurement") && json_object_get(config,"repetitions") &&
              json_object_get(saved,"page_order") && !json_object_get(saved,"placement_version")))
            put(job,"placement_version",json_integer(3));
        profile=json_incref(json_object_get(c.plan,"passes_by_scale"));
        json_object_del(c.plan,"passes_by_scale");
        put(c.plan,"passes",json_integer(profile_passes(profile,opt->scale)));
    }
    if (fault || opt->config_path || opt->scale || json_object_size(opt->parameters)) {
        if (config) {
            if (scan && json_object_get(config,"passes_by_scale")) {
                json_decref(profile);
                profile=json_incref(get(config,"passes_by_scale"));
                origin="user-config";
                require(!json_object_get(config,"passes"),"choose passes or passes_by_scale");
                put(c.plan,"passes",json_integer(profile_passes(profile,opt->scale)));
                json_object_del(config,"passes_by_scale");
            } else if (scan && json_object_get(config,"scale") && !json_object_get(config,"passes")) {
                /* A saved scale from before fixed work ran one pass. */
                put(c.plan,"passes",json_integer(1));
            }
        }
        apply_case_parameters(measurement_by_name(string(c.plan,"measurement")),c.plan,config,arguments,opt->scale);
        if (scan) {
            Count passes=opt->passes ? opt->passes : integer(c.plan,"passes");
            if (opt->workload_mode) {
                int fixed=workload_mode_passes(opt->workload_mode);
                if (fixed) passes=fixed;
                else {
                    require(opt->scale && profile,"extended requires a named scale and passes_by_scale");
                    passes=profile_passes(profile,opt->scale);
                    reference=json_pack("{s:s,s:O}","source",origin,"passes_by_scale",profile);
                }
            }
            require(passes>=1 && passes<=G_MAXINT,"passes must be a positive integer");
            c.passes=opt->min_timed_ms ? 0 : passes;
            if (c.passes) put(c.plan,"passes",json_integer(c.passes));
            else json_object_del(c.plan,"passes");
        }
        if ((fault || opt->scale) && opt->repetitions && c.measurement->repeatable)
            put(c.plan,"repetitions",json_integer(opt->repetitions));
        if (opt->scale) put(c.plan,"scale",json_string(opt->scale));
        g_free(data);
        data=dump_yaml(c.plan);
        write_text(input,data);
    }
    if (!strcmp(c.measurement->name,"mapping_cost")) {
        bool supported=!strcmp(id,"do_fault_around/dense_access/forward") ||
                       !strcmp(id,"do_fault_around/dense_access/shuffled") ||
                       !strcmp(id,"do_fault_around/sparse_access/fixed_stride") ||
                       !strcmp(id,"do_fault_around/normal/tile_column");
        Json *mapping=json_object_get(c.plan,"mapping");
        if (json_object_get(mapping,"threads"))
            require(supported,"--threads is supported only by dense_access/forward, dense_access/shuffled, "
                    "sparse_access/fixed_stride and normal/tile_column");
        else if (supported) put(mapping,"threads",json_integer(1));
    }
    const char *name=strrchr(id,'/')+1;
    put(c.plan,"name",json_string(name));
    if (!opt->repetitions) {
        Count n=json_object_get(c.plan,"repetitions") ? integer(c.plan,"repetitions") : 1;
        require(n>=1 && n<=G_MAXINT,"case repetitions must be a positive integer within the --repeat limit");
        opt->repetitions=(unsigned)n;
    }
    require(opt->repetitions==1 || c.measurement->repeatable,"this measurement requires one repetition");
    g_autofree char *digest=sha256(data,strlen(data));
    Json *manifest=json_pack("{s:s,s:s,s:s,s:s,s:i}","event","case","id",id,"config_sha256",digest,
                            "measurement",c.measurement->name,"repetitions",(int)opt->repetitions);
    if (opt->scale) put(manifest,"scale",json_string(opt->scale));
    if (opt->workload_mode) put(manifest,"workload_mode",json_string(opt->workload_mode));
    if (reference) put(manifest,"reference_schedule",json_incref(reference));
    if (fault) put(manifest,"fault_around_evidence_version",json_integer(1));
    if (!strcmp(c.measurement->name,"repeated_exec"))
        json_object_set(manifest,"path_order_version",get(c.plan,"path_order_version"));
    if (json_object_get(c.plan,"mapping_sharing"))
        json_object_set(manifest,"mapping_sharing",get(c.plan,"mapping_sharing"));
    if (c.passes) {
        require(c.passes<=G_MAXINT/opt->repetitions,"too many scans across repetitions");
        put(manifest,"passes",json_integer(c.passes));
    }
    if (opt->min_timed_ms) {
        put(c.plan,"min_timed_ms",json_integer(opt->min_timed_ms));
        put(manifest,"min_timed_ms",json_integer(opt->min_timed_ms));
    }
    emit(&c,manifest);
    if (c.measurement->repeatable) put(c.plan,"repetitions",json_integer(opt->repetitions));
    g_autoptr(Json) host=host_resources(case_work_parent(&c));
    record_provenance(&c,host);
    c.measurement->resolve(&c,host);
    if (opt->workload_mode) put(c.plan,"workload_mode",json_string(opt->workload_mode));
    if (reference) put(c.plan,"reference_schedule",json_incref(reference));
    Json *app=get(c.plan,"applicability");
    save_plan(&c);
    int rc=0;
    if (!strcmp(string(app,"status"),"unsupported")) {
        g_autoptr(GString) why=g_string_new(NULL);
        size_t i;
        Json *reason;
        json_array_foreach(get(app,"reasons"),i,reason) {
            if (i) g_string_append(why,", ");
            g_string_append(why,json_string_value(reason));
        }
        emit(&c,json_pack("{s:s,s:s}","event","skipped","reason",why->str));
        printf("Skipped %s (%s)\n",id,why->str);
        rc=77;
        goto done;
    }
    if (opt->preview) {
        printf("Resolved %s in %s/resolved.yaml\n",id,dir);
        goto done;
    }
    rc=execute_case(&c);
    if (!rc) {
        g_autoptr(Json) report=summarize(rows);
        g_autofree char *path=g_build_filename(dir,"summary.json",NULL);
        save_json(path,report);
        if (json_object_get(report,"mapping_helper"))
            puts("Shared file control · persistent helper mapping verified");
        if (!c.measurement->prints_batches && json_object_get(report,"timed_batches")) print_batches(name,get(report,"timed_batches"));
        else if (c.measurement->print) c.measurement->print(string(c.plan,"name"),report);
        else printf("Completed %s\n",id);
    }
done:
    error_rows=NULL;
    fclose(stream);
    json_decref(c.plan);
    g_free(c.work);
    return rc;
}

static bool selection_setup(const Options *opt,GHashTable *matches)
{
    g_autoptr(GList) sources=g_hash_table_get_values(matches);
    for (GList *it=sources;it;it=it->next) {
        g_autofree char *data=slurp(it->data);
        g_autoptr(Json) plan=case_plan(opt,it->data,data,NULL,NULL);
        const Measurement *driver=case_measurement(plan);
        if (opt->repetitions>1 && !driver->repeatable) {
            fprintf(stderr,"khbench: --repeat is unsupported for measurement '%s'\n",driver->name);
            return false;
        }
    }
    return true;
}

int main(int argc,char **argv)
{
    g_autofree char *exe=realpath("/proc/self/exe",NULL);
    require(exe!=NULL,"locate KHBench executable");
    g_autofree char *bindir=g_path_get_dirname(exe), *above=g_path_get_dirname(bindir);
    g_autofree char *beside=g_build_filename(bindir,"testcases",NULL), *parent_cases=g_build_filename(above,"testcases",NULL);
    bool colocated=g_file_test(beside,G_FILE_TEST_IS_DIR);
    const char *root=colocated ? bindir : above, *cases=colocated ? beside : parent_cases;
    const struct option common[]={
        {"help",0,NULL,'h'},{"list",0,NULL,'l'},{"resolve-only",0,NULL,'r'},
        {"scratch",1,NULL,'s'},{"build",1,NULL,'b'},{"output-dir",1,NULL,'o'},{"summarize",1,NULL,'S'},
        {"repeat",1,NULL,'n'},{"min-timed-ms",1,NULL,'T'},{"workload-passes",1,NULL,'P'},
        {"config",1,NULL,'f'},{"workload",1,NULL,'W'},{"workload-scale",1,NULL,'z'},
        {"case-filter",1,NULL,'F'},{"workload-mode",1,NULL,'M'}
    };
    g_autoptr(GArray) options=g_array_new(TRUE,FALSE,sizeof(struct option));
    g_array_append_vals(options,common,G_N_ELEMENTS(common));
    add_parameter_options(options);
    g_autoptr(Json) parameters=json_object();
    g_autoptr(Json) filters=json_object();
    const char *scratch_arg="/var/tmp", *build_arg=NULL, *out_arg=NULL, *archive=NULL, *config_arg=NULL;
    const char *workload=NULL,*scale=NULL,*mode=NULL;
    bool list=false, preview=false;
    guint64 min_timed_ms=0, passes=0, repetitions=0; /* An omitted --repeat uses each selected case's YAML. */
    for (;;) {
        int index=0, ch=getopt_long(argc,argv,"h",(struct option *)options->data,&index);
        if (ch==-1) break;
        switch (ch) {
        case 'h': {
            usage(stdout);
            /* Archived measurement readers stay registered for --summarize.
             * Only advertise parameters of cases in the installed catalog. */
            if (!g_file_test(cases,G_FILE_TEST_IS_DIR)) return 0;
            g_autoptr(GHashTable) installed=find_cases(cases,"*",NULL,NULL,false);
            if (installed) print_parameter_options(stdout,installed);
            return 0;
        }
        case 'l': list=true; break;
        case 'r': preview=true; break;
        case 's': scratch_arg=optarg; break;
        case 'b': build_arg=optarg; break;
        case 'o': out_arg=optarg; break;
        case 'f': config_arg=optarg; break;
        case 'W': workload=optarg; break;
        case 'F': {
            g_auto(GStrv) pair=g_strsplit(optarg,"=",2);
            if (!pair[0] || !*pair[0] || !pair[1])
                return argument_error("--case-filter requires FIELD=VALUE");
            if (!identifier(pair[1]) || json_object_get(filters,pair[0]))
                return argument_error("--case-filter requires a value and each field only once");
            g_auto(GStrv) parts=g_strsplit(pair[0],".",-1);
            for (char **part=parts; *part; part++)
                if (!identifier(*part)) return argument_error("invalid --case-filter field");
            put(filters,pair[0],json_string(pair[1]));
            break;
        }
        case 'M':
            if (mode || workload_mode_passes(optarg)<0)
                return argument_error("choose one --workload-mode: quick, standard or extended");
            mode=optarg;
            break;
        case 'z':
            scale=case_scale_name(optarg);
            if (!scale) return argument_error("--workload-scale requires S, M or L (small, medium or large)");
            break;
        case PARAMETER_OPTION: put(parameters,g_array_index(options,struct option,index).name,json_string(optarg)); break;
        case 'S': archive=optarg; break;
        case 'P':
            if (!g_ascii_string_to_unsigned(optarg,10,1,G_MAXINT,&passes,NULL))
                return argument_error("--workload-passes requires a positive integer");
            break;
        case 'T':
            if (!g_ascii_string_to_unsigned(optarg,10,1,G_MAXINT,&min_timed_ms,NULL))
                return argument_error("--min-timed-ms requires a positive integer");
            break;
        case 'n':
            if (!g_ascii_string_to_unsigned(optarg,10,1,G_MAXINT,&repetitions,NULL))
                return argument_error("--repeat requires a positive integer");
            break;
        default: usage(stderr); return 2;
        }
    }
    int count=argc-optind;
    if (workload && (list || archive || count<2 || count>3 || !identifier(workload)))
        return argument_error("--workload requires a named case and workload");
    char **sel=argv+optind;
    if (mode && (!count || strcmp(sel[0],"do_fault_around") || list || archive))
        return argument_error("--workload-mode applies to running or resolving do_fault_around");
    if (mode && (passes || min_timed_ms))
        return argument_error("choose one of --workload-mode, --workload-passes or --min-timed-ms");
    if (passes && (!count || strcmp(sel[0],"do_fault_around") || list || archive || min_timed_ms))
        return argument_error("--workload-passes requires do_fault_around and cannot accompany --min-timed-ms");
    if (min_timed_ms && (!count || strcmp(sel[0],"do_fault_around") || list || archive))
        return argument_error("--min-timed-ms applies to running or resolving do_fault_around");
    bool custom=config_arg || json_object_size(parameters);
    if (custom && (list || archive)) return argument_error("case parameters apply to running or resolving a case");
    if (repetitions && (list || archive)) return argument_error("--repeat applies to running or resolving cases");
    if (scale && (list || archive)) return argument_error("--workload-scale applies to running or resolving cases");
    if (archive) {
        if (count || list || preview || json_object_size(filters)) return argument_error("--summarize takes a measurement rows file");
        g_autoptr(Json) report=summarize(archive);
        require(!json_dumpf(report,stdout,JSON_INDENT(2)),"write summary");
        putchar('\n');
        return !g_strcmp0(json_string_value(json_object_get(report,"validity")),"inapplicable") ? 77 : 0;
    }
    if (count<1 || count>3) { usage(stderr); return 2; }
    for (int i=0;i<count;i++) if (!identifier(sel[i])) return argument_error("invalid heuristic, anomaly or case name");
    if (!colocated && !g_file_test(parent_cases,G_FILE_TEST_IS_DIR)) {
        fprintf(stderr,"khbench: cannot find testcase catalog. Searched %s and %s\n",beside,parent_cases);
        return 2;
    }
    const char *selection[]={sel[0],count>=2 ? sel[1] : NULL,count==3 ? sel[2] : NULL};
    g_autoptr(GHashTable) matches=find_cases(cases,selection[0],selection[1],selection[2],false);
    if (!matches) return 2;
    if (json_object_size(filters) && !filter_catalog_cases(root,selection[0],filters,matches)) return 2;
    /* A full make invocation has no scan size or pass count. Keep an
     * explicitly scaled or batched sweep confined to the scan workloads. */
    if (scale || mode || passes || min_timed_ms) {
        GHashTableIter it;
        gpointer id;
        g_hash_table_iter_init(&it,matches);
        while (g_hash_table_iter_next(&it,&id,NULL))
            if (g_str_has_prefix(id,"do_fault_around/applications/")) g_hash_table_iter_remove(&it);
        if (!g_hash_table_size(matches))
            return argument_error("application cases run one complete command per repetition; use --repeat");
    }
    if (workload && g_hash_table_size(matches)!=1) return argument_error("--workload requires one selected case");
    bool sharing_only=!config_arg && !strcmp(selection[0],"do_fault_around") &&
        json_object_size(parameters)==1 && json_object_get(parameters,"mapping-sharing");
    if (custom && g_hash_table_size(matches)!=1 && !sharing_only)
        return argument_error("select one case when supplying case parameters");
    if (sharing_only) {
        const char *raw=string(parameters,"mapping-sharing");
        g_autoptr(Json) value=parse_yaml(raw,strlen(raw));
        const char *sharing=json_string_value(value);
        if (g_strcmp0(sharing,"shared") && g_strcmp0(sharing,"exclusive"))
            return argument_error("--mapping-sharing must be exclusive or shared");
    }
    struct utsname host;
    require(!uname(&host),"uname failed");
    g_autofree char *uuid=g_uuid_string_random();
    g_autoptr(GDateTime) now=g_date_time_new_now_utc();
    g_autofree char *stamp=g_date_time_format(now,"%Y%m%dT%H%M%SZ");
    /* A compact unique component also gives systemd a short service name. */
    char short_id[13];
    size_t written=0;
    for (const char *p=uuid; *p && written<12; p++) if (*p!='-') short_id[written++]=*p;
    short_id[written]=0;
    g_autofree char *run_name=g_strdup_printf("%s-%s-%s",host.nodename,stamp,short_id);
    g_autofree char *parent=g_path_get_dirname(root);
    g_autofree char *default_out=g_build_filename(parent,"runs",run_name,NULL), *default_build=g_build_filename(root,"build",NULL);
    g_autofree char *out=NULL,*scratch=NULL,*build=NULL,*config=NULL;
    if (config_arg) {
        config=absolute_path(config_arg);
        if (!g_file_test(config,G_FILE_TEST_IS_REGULAR)) return argument_error("--config must name an existing YAML file");
    }
    Options opt={.root=root,.preview=preview,.case_filters=filters,
                 .repetitions=(unsigned)repetitions,.min_timed_ms=(unsigned)min_timed_ms,.passes=(unsigned)passes,.config_path=config,.parameters=parameters,
                 .workload=workload,.scale=scale,.workload_mode=mode};
    g_autoptr(Json) personal=NULL;
    if (config) {
        g_autofree char *raw=slurp(config);
        personal=parse_yaml(raw,strlen(raw));
        if (json_object_get(personal,"scale")) {
            const char *saved=case_scale_name(json_string_value(json_object_get(personal,"scale")));
            if (!saved || json_object_get(personal,"scales") || (scale && strcmp(scale,saved)))
                return argument_error("saved scale must match the selected workload scale and cannot specify scales");
            opt.scale=saved;
        }
    }
    if (!list) {
        opt.output=out=absolute_path(out_arg?out_arg:default_out);
        opt.scratch=scratch=absolute_path(scratch_arg);
        opt.build=build=absolute_path(build_arg?build_arg:default_build);
        if (inside(out,root)) return argument_error("--output-dir must be outside the KHBench directory");
        if (inside(scratch,cases) || inside(build,cases)) return argument_error("build and scratch paths must be outside testcases/");
        if (!g_file_test(scratch,G_FILE_TEST_IS_DIR) || (!preview && !g_file_test(build,G_FILE_TEST_IS_DIR)) || !access(out,F_OK))
            return argument_error("build and scratch must exist, and the selected output directory must be new");
        /* A mixed heuristic sweep applies the mapping control to compatible
         * cases only. An explicitly selected incompatible case still rejects it. */
        if (sharing_only && g_hash_table_size(matches)>1) {
            g_autoptr(GList) sources=g_hash_table_get_values(matches);
            for (GList *it=sources;it;it=it->next) {
                g_autofree char *data=slurp(it->data);
                g_autoptr(Json) plan=case_plan(&opt,it->data,data,NULL,personal);
                if (supports_mapping_sharing(case_measurement(plan),plan)) {
                    opt.mapping_sharing_sweep=true;
                    break;
                }
            }
            if (!opt.mapping_sharing_sweep)
                return argument_error("no selected case supports --mapping-sharing");
        }
        if ((repetitions>1 || (!preview && !geteuid())) && !selection_setup(&opt,matches)) return 2;
        g_autofree char *output_parent=g_path_get_dirname(out);
        if (g_mkdir_with_parents(output_parent,0755) || mkdir(out,0755)) fail("create %s: %s",out,strerror(errno));
        if (!preview) printf("Results in %s\n",out);
    }
    struct sigaction action={.sa_handler=caught};
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT,&action,NULL);
    sigaction(SIGTERM,&action,NULL);
    signal(SIGPIPE,SIG_IGN);
    unsigned completed=0, skipped=0, failed=0;
    g_autoptr(GList) ids=g_list_sort(g_hash_table_get_keys(matches),(GCompareFunc)g_strcmp0);
    for (GList *it=ids;it && !interrupted;it=it->next) {
        const char *id=it->data, *src=g_hash_table_lookup(matches,id);
        if (list) {
            puts(id);
            continue;
        }
        g_autofree char *data=slurp(src);
        g_autoptr(Json) plan=case_plan(&opt,src,data,NULL,personal);
        Json *profiles=json_object_get(personal,"scales");
        if (!profiles) profiles=json_object_get(plan,"scales");
        bool all=profiles && !opt.scale &&
            !uses_scale_override(case_measurement(plan),profiles,personal,parameters);
        Json *orders=folio_schedule(plan,personal,parameters);
        size_t order_count=orders ? json_array_size(orders) : 1;
        size_t scale_count=all ? G_N_ELEMENTS(case_scales) : 1;
        for (size_t i=0;i<scale_count*order_count && !interrupted;i++) {
            Options job=opt;
            Json *order=json_array_get(orders,i%order_count);
            g_autofree char *subdir=NULL;
            if (all) {
                job.scale=case_scales[i/order_count];
                job.output=subdir=g_build_filename(out,job.scale,NULL);
            }
            if (order) printf("[order-%d] ",(int)json_integer_value(order));
            if (job.scale) printf("[%s] %s\n",job.scale,id);
            else if (order) puts(id);
            fflush(NULL);
            pid_t parent_pid=getpid(), pid=fork();
            if (pid<0) fail("fork case: %s",strerror(errno));
            if (!pid) {
                prctl(PR_SET_PDEATHSIG,SIGTERM);
                if (getppid()!=parent_pid) _exit(1);
                exit(run_one(&job,src,id,order));
            }
            int rc=wait_child(pid,false);
            if (!rc) completed++;
            else if (rc==77) skipped++;
            else failed++;
        }
    }
    if (!list && (skipped || failed || completed>1))
        printf("%u %s, %u skipped, %u failed\n",completed,preview?"resolved":"completed",skipped,failed);
    return interrupted ? 128+interrupted : failed ? 1 : skipped ? 77 : 0;
}
