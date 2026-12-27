#include "hb.h"

static bool declared_path(const Measurement *driver,const char *path)
{
    if (driver->repeatable && !strcmp(path,"repetitions")) return true;
    for (const Parameter *p=driver->parameters; p && p->flag; p++)
        if (!strcmp(p->path,path)) return true;
    return false;
}

/* Old buffer-reuse YAML and --placement-control refer to the same setting. */
static const char *setting_key(const Measurement *driver,const Json *parent,const char *key)
{
    if (!strcmp(driver->name,"buddy_placement") && !strcmp(key,"control") && json_object_get(parent,"hold_neighbors"))
        return "hold_neighbors";
    return key;
}

/* Keep unspecified siblings when a personal file changes a nested setting. */
static void overlay(const Measurement *driver,Json *target,const Json *input,const char *prefix)
{
    require(json_is_object(input),"case configuration must be a YAML mapping");
    const char *key;
    Json *value;
    json_object_foreach((Json *)input,key,value) {
        g_autofree char *path=*prefix ? g_strconcat(prefix,".",key,NULL) : g_strdup(key);
        const char *name=setting_key(driver,target,key);
        Json *current=json_object_get(target,name);
        if (strcmp(name,key) && json_object_get(input,name) && !json_equal(value,json_object_get(input,name)))
            fail("conflicting values for '%s' and '%s'",key,name);
        if (!current && (strchr(key,'.') || !declared_path(driver,path))) fail("unknown configuration field '%s'",path);
        bool fixed = !strcmp(path,"measurement") || !strcmp(path,"base_case") || !strcmp(path,"base_case_sha256") ||
                     !strcmp(path,"scale") || !strcmp(path,"scales") ||
                     !strcmp(path,"initial_cache") || !strcmp(path,"workloads.application.operation") || !strcmp(path,"default_workload") || !strcmp(path,"workload_variant") ||
                     (!strcmp(path,"workloads.reader.pattern") && !declared_path(driver,path));
        if (fixed && !json_equal(current,value)) fail("'%s' must match the selected catalog case",path);
        if (json_is_object(current)) {
            if (!json_is_object(value)) fail("'%s' must be a mapping",path);
            overlay(driver,current,value,path);
        } else {
            if (json_is_object(value) || json_is_array(value)!=json_is_array(current))
                fail("unexpected value type for '%s'",path);
            require(!json_object_set(target,name,value),"apply configuration field");
        }
    }
}

const char *const case_scales[3]={"small","medium","large"};

const char *case_scale_name(const char *name)
{
    if (name && *name) {
        for (size_t i=0;i<G_N_ELEMENTS(case_scales);i++)
            if (!g_ascii_strcasecmp(name,case_scales[i]) ||
                (!name[1] && g_ascii_tolower(name[0])==case_scales[i][0])) return case_scales[i];
    }
    return NULL;
}

/* An explicit fixture size replaces the size profiles. Do not label three
 * copies of a single custom workload as different scales. */
static bool overrides_leaf(const Json *profile,const Json *config)
{
    const char *key;
    Json *value;
    json_object_foreach((Json *)profile,key,value) {
        Json *other=json_object_get(config,key);
        if (other && (!json_is_object(value) || overrides_leaf(value,other))) return true;
    }
    return false;
}

bool uses_scale_override(const Measurement *driver,const Json *profiles,const Json *config,const Json *args)
{
    const char *name;
    Json *profile;
    json_object_foreach((Json *)profiles,name,profile) {
        if (config && overrides_leaf(profile,config)) return true;
        for (const Parameter *p=driver->parameters; p && p->flag; p++) {
            if (!json_object_get(args,p->flag)) continue;
            g_auto(GStrv) parts=g_strsplit(p->path,".",-1);
            Json *field=profile;
            for (char **key=parts; *key; key++) field=json_object_get(field,*key);
            if (field) return true;
        }
    }
    return false;
}

void apply_case_parameters(const Measurement *driver,Json *plan,const Json *config,const Json *arguments,
                           const char *scale)
{
    require(!config || json_is_object(config),"case configuration must be a YAML mapping");
    Json *scales=config ? json_object_get(config,"scales") : NULL;
    if (!scales) scales=json_object_get(plan,"scales");
    if (scales) {
        require(json_is_object(scales) && json_object_size(scales)==G_N_ELEMENTS(case_scales),
                "scales must define small, medium and large");
        for (size_t i=0;i<G_N_ELEMENTS(case_scales);i++) {
            Json *profile=json_object_get(scales,case_scales[i]);
            if (!json_is_object(profile) || !json_object_size(profile))
                fail("scales.%s must be a nonempty mapping",case_scales[i]);
            require(!json_object_get(profile,"repetitions"),"use --repeat independently of --workload-scale");
        }
    }
    if (scale) {
        require(scales!=NULL,"this testcase has no workload scales");
        overlay(driver,plan,get(scales,scale),"");
        /* Archive the selected parameters and keep the definition in the source YAML. */
        json_object_del(plan,"scales");
    }
    if (config) {
        g_autoptr(Json) common=json_copy((Json *)config);
        json_object_del(common,"scales");
        if (json_object_get(common,"scale")) {
            require(scale && !json_object_get(config,"scales") &&
                    !g_strcmp0(scale,case_scale_name(string(config,"scale"))),
                    "saved scale must match the selected workload scale");
            json_object_del(common,"scale");
        }
        overlay(driver,plan,common,"");
    }
    const char *flag;
    Json *raw;
    json_object_foreach((Json *)arguments,flag,raw) {
        const Parameter *p=driver->parameters;
        while (p && p->flag && strcmp(flag,p->flag)) p++;
        if (!p || !p->flag) fail("--%s is unsupported for measurement '%s'",flag,driver->name);
        const char *text=json_string_value(raw);
        g_autoptr(Json) value=parse_yaml(text,strlen(text));
        if (json_is_null(value) || json_is_object(value) || json_is_array(value))
            fail("--%s requires a scalar value",flag);
        g_auto(GStrv) parts=g_strsplit(p->path,".",-1);
        Json *parent=plan;
        char **key=parts;
        for (;key[1];key++) parent=get(parent,*key);
        require(!json_object_set(parent,setting_key(driver,parent,*key),value),"apply command-line parameter");
    }
    if (driver->normalize) driver->normalize(plan,config,arguments);
}
