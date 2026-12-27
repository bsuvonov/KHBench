#include "hb.h"

/* Filters describe catalog defaults. They never change a workload input or
 * contribute evidence to its measured qualification. */
static bool field_matches(Json *entry,const char *key,const char *target)
{
    g_auto(GStrv) path=g_strsplit(key,".",-1);
    Json *field=entry;
    for (char **part=path; *part; part++) field=json_object_get(field,*part);
    if (!g_strcmp0(json_string_value(field),target)) return true;
    size_t i;
    Json *item;
    json_array_foreach(field,i,item)
        if (!g_strcmp0(json_string_value(item),target)) return true;
    return false;
}

static bool matches_filters(Json *entry,Json *filters)
{
    const char *key;
    Json *target;
    json_object_foreach(filters,key,target)
        if (!field_matches(entry,key,json_string_value(target))) return false;
    return true;
}

bool filter_catalog_cases(const char *root,const char *heuristic,Json *filters,GHashTable *cases)
{
    g_autofree char *path=g_build_filename(root,"catalog","anomalies.yaml",NULL);
    if (!g_file_test(path,G_FILE_TEST_IS_REGULAR)) {
        fprintf(stderr,"khbench: --case-filter needs %s\n",path);
        return false;
    }
    g_autofree char *raw=slurp(path);
    g_autoptr(Json) catalog=parse_yaml(raw,strlen(raw));
    Json *section=json_object_get(get(catalog,"heuristics"),heuristic);
    const char *groups[]={"anomalies","interactions","normal_cases","applications"};
    g_autoptr(GHashTable) selected=g_hash_table_new(g_str_hash,g_str_equal);
    for (size_t k=0;k<G_N_ELEMENTS(groups);k++) {
        size_t i,j;
        Json *group,*benchmark;
        json_array_foreach(json_object_get(section,groups[k]),i,group) {
            json_array_foreach(json_object_get(group,"benchmarks"),j,benchmark) {
                if (matches_filters(benchmark,filters))
                    g_hash_table_add(selected,(gpointer)string(benchmark,"case_file"));
            }
        }
    }
    /* Intersect with ordinary case discovery. A secondary label never adds a
     * second copy of a case or overrides a positional selector. */
    GHashTableIter it;
    gpointer key;
    g_hash_table_iter_init(&it,cases);
    while (g_hash_table_iter_next(&it,&key,NULL)) {
        g_autofree char *file=g_strdup_printf("testcases/%s.yaml",(char *)key);
        if (!g_hash_table_contains(selected,file)) g_hash_table_iter_remove(&it);
    }
    if (g_hash_table_size(cases)) return true;
    fputs("khbench: no selected testcase matches --case-filter\n",stderr);
    return false;
}
