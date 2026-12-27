#include "hb.h"
#include <getopt.h>

extern const Measurement *const __start_hb_measurements[], *const __stop_hb_measurements[];

void add_parameter_options(GArray *options)
{
    for (const Measurement *const *d=__start_hb_measurements; d<__stop_hb_measurements; d++) {
        for (const Parameter *p=(*d)->parameters; p && p->flag; p++) {
            guint i=0;
            while (i<options->len && strcmp(g_array_index(options,struct option,i).name,p->flag)) i++;
            if (i<options->len) {
                require(g_array_index(options,struct option,i).val==PARAMETER_OPTION,"parameter collides with a runner option");
                continue;
            }
            struct option entry={p->flag,required_argument,NULL,PARAMETER_OPTION};
            g_array_append_val(options,entry);
        }
    }
}

void print_parameter_options(FILE *out,GHashTable *installed)
{
    /* Every inherited measurement has a defining YAML in this same set. */
    g_autoptr(Json) drivers=json_object();
    GHashTableIter it;
    gpointer path;
    g_hash_table_iter_init(&it,installed);
    while (g_hash_table_iter_next(&it,NULL,&path)) {
        g_autofree char *data=slurp(path);
        g_autoptr(Json) spec=parse_yaml(data,strlen(data));
        const char *name=json_string_value(json_object_get(spec,"measurement"));
        if (name) put(drivers,name,json_true());
    }
    for (const Measurement *const *d=__start_hb_measurements; d<__stop_hb_measurements; d++) {
        if (!(*d)->parameters || !json_object_get(drivers,(*d)->name)) continue;
        fprintf(out,"\n%s parameters (command-line option and YAML field)\n",(*d)->name);
        for (const Parameter *p=(*d)->parameters; p->flag; p++)
            fprintf(out,"  --%-22s VALUE   %s\n",p->flag,p->path);
    }
}

const Measurement *measurement_by_name(const char *name)
{
    for (const Measurement *const *d=__start_hb_measurements; d<__stop_hb_measurements; d++)
        if (!strcmp((*d)->name,name)) return *d;
    fail("unknown measurement '%s'",name);
}

bool former_case_matches(const Json *spec, const char *name, const char *requested)
{
    return !g_strcmp0(requested, name) ||
           !g_strcmp0(requested, json_string_value(json_object_get(spec, "name"))) ||
           !g_strcmp0(requested, json_string_value(json_object_get(spec, "former_anomaly")));
}

const Measurement *archived_measurement(const Json *events)
{
    const Measurement *found=NULL;
    for (const Measurement *const *d=__start_hb_measurements; d<__stop_hb_measurements; d++) {
        if (!json_object_get(events,(*d)->events[0])) continue;
        require(!found,"ambiguous measurement in archive");
        found=*d;
    }
    return found;
}

bool measurement_uses_event(const Measurement *driver, const char *event)
{
    if (driver) {
        for (const char *const *p=driver->events; *p; p++)
            if (!strcmp(*p,event)) return true;
        return false;
    }
    for (const Measurement *const *d=__start_hb_measurements; d<__stop_hb_measurements; d++)
        if (measurement_uses_event(*d,event)) return true;
    return false;
}
