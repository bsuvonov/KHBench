#include "hb.h"
#include <glob.h>

static Json *text_value(const char *s)
{
    return s && *s ? json_string(s) : json_null();
}

static Json *sys_value(const char *dir,const char *field)
{
    g_autofree char *path=g_build_filename(dir,field,NULL);
    g_autofree char *v=read_optional(path);
    return text_value(v);
}

static Json *cpu_groups(void)
{
    g_autofree char *raw=read_optional("/proc/cpuinfo");
    if (!raw) return json_null();
    g_auto(GStrv) blocks=g_strsplit(raw,"\n\n",-1);
    Json *groups=json_array();
    for (char **b=blocks;*b;b++) {
        g_auto(GStrv) fields=g_strsplit(*b,"\n",-1);
        const char *model=NULL,*microcode=NULL,*cpu=NULL;
        for (char **line=fields;*line;line++) {
            char *v=strchr(*line,':');
            if (!v) continue;
            *v++=0;
            const char *k=g_strstrip(*line);
            v=g_strstrip(v);
            if (!strcmp(k,"processor")) cpu=v;
            if (!strcmp(k,"model name") || !strcmp(k,"cpu model") || !strcmp(k,"Hardware")) model=v;
            if (!strcmp(k,"microcode")) microcode=v;
        }
        if (!cpu || !g_ascii_isdigit(*cpu)) continue;
        Json *group=NULL;
        for (size_t i=0;i<json_array_size(groups);i++) {
            Json *g=json_array_get(groups,i);
            if (!g_strcmp0(model,json_string_value(get(g,"model"))) &&
                !g_strcmp0(microcode,json_string_value(get(g,"microcode")))) { group=g; break; }
        }
        if (!group) {
            group=json_pack("{s:o,s:o,s:o}","model",text_value(model),"microcode",text_value(microcode),"cpus",json_array());
            add(groups,group);
        }
        add(get(group,"cpus"),json_integer(g_ascii_strtoll(cpu,NULL,10)));
    }
    return groups;
}

static Json *sys_groups(const char *pattern,const char *const fields[])
{
    glob_t matches={0};
    Json *out=json_object();
    if (!glob(pattern,0,NULL,&matches)) {
        for (size_t i=0;i<matches.gl_pathc;i++) {
            const char *dir=matches.gl_pathv[i];
            Json *row=json_object();
            for (const char *const *f=fields;*f;f++) put(row,*f,sys_value(dir,*f));
            put(out,strrchr(dir,'/')+1,row);
        }
    }
    globfree(&matches);
    return out;
}

/* A missing optional tool or a source distribution without .git still runs. */
static char *capture(char **args,bool stderr_version)
{
    char *env[]={"PATH=/usr/sbin:/usr/bin:/sbin:/bin","LC_ALL=C","GIT_OPTIONAL_LOCKS=0",
                 "GIT_CONFIG_NOSYSTEM=1","GIT_CONFIG_GLOBAL=/dev/null",NULL};
    g_autofree char *out=NULL,*err=NULL;
    int status;
    if (!g_spawn_sync(NULL,args,env,G_SPAWN_SEARCH_PATH_FROM_ENVP,NULL,NULL,&out,&err,&status,NULL) || status) return NULL;
    return g_strdup(g_strstrip(stderr_version && *err ? err : out));
}

static Json *implementation(const char *root)
{
    g_autofree char *safe=g_strconcat("safe.directory=",root,NULL);
    char *git[]={"git","-c",safe,"-C",(char *)root,"rev-parse","--show-prefix",NULL,NULL,NULL,NULL};
    g_autofree char *prefix=capture(git,false), *revision=NULL, *changes=NULL;
    if (prefix && !*prefix) {
        git[6]="HEAD";
        revision=capture(git,false);
        git[5]="status"; git[6]="--porcelain=v1"; git[7]="--untracked-files=normal";
        changes=capture(git,false);
    }
    g_autoptr(GMappedFile) exe=g_mapped_file_new("/proc/self/exe",FALSE,NULL);
    g_autofree char *digest=exe ? sha256(g_mapped_file_get_contents(exe),g_mapped_file_get_length(exe)) : NULL;
    return json_pack("{s:o,s:o,s:o}","git_commit",text_value(revision),"dirty",
                     changes ? json_boolean(*changes!=0) : json_null(),"runner_sha256",text_value(digest));
}

void record_provenance(Case *c,Json *host)
{
    const char *base="/sys/devices/system/cpu";
    Json *cpu=json_object();
    put(cpu,"models",cpu_groups());
    put(cpu,"smt_active",sys_value(base,"smt/active"));
    put(cpu,"smt_control",sys_value(base,"smt/control"));
    put(cpu,"intel_no_turbo",sys_value(base,"intel_pstate/no_turbo"));
    put(cpu,"cpufreq_boost",sys_value(base,"cpufreq/boost"));
    put(cpu,"frequency_policies",sys_groups("/sys/devices/system/cpu/cpufreq/policy[0-9]*",
        (const char *const[]){"related_cpus","scaling_governor","scaling_driver","boost",NULL}));
    put(host,"cpu",cpu);
    put(host,"numa_nodes",sys_groups("/sys/devices/system/node/node[0-9]*",(const char *const[]){"cpulist","distance",NULL}));
    put(host,"effective_uid",json_integer(geteuid()));
    put(host,"effective_gid",json_integer(getegid()));
    put(c->plan,"khbench",implementation(c->opt->root));
}
