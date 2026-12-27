#include "hb.h"
#include <sys/prctl.h>
#include <sys/wait.h>

volatile sig_atomic_t interrupted;

int wait_child(pid_t pid, bool group)
{
    int status;
    for (;;) {
        if (interrupted) kill(group ? -pid : pid,group ? SIGKILL : SIGTERM);
        if (waitpid(pid,&status,0)==pid) break;
        if (errno!=EINTR) fail("waitpid: %s",strerror(errno));
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128+WTERMSIG(status) : 1;
}

static void set_workload_environment(Case *c,const char *home)
{
    g_autoptr(Json) env=json_pack("{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s}",
        "PATH","/usr/sbin:/usr/bin:/sbin:/bin", "LC_ALL","C", "TZ","UTC",
        "HOME",home, "TMPDIR",home, "PYTHONHASHSEED","0", "PYTHONNOUSERSITE","1",
        "PYTHONDONTWRITEBYTECODE","1");
    /* Keep the launcher identity for privileged runs. */
    const char *const forwarded[]={"SUDO_UID","SUDO_GID"};
    g_auto(GStrv) inherited=g_get_environ();
    if (clearenv()) fail("clear workload environment: %s",strerror(errno));
    const char *key;
    Json *value;
    json_object_foreach(env,key,value)
        if (setenv(key,json_string_value(value),1)) fail("set workload environment: %s",strerror(errno));
    g_autoptr(Json) forwarded_names=json_array();
    for (size_t i=0;i<G_N_ELEMENTS(forwarded);i++) {
        const char *entry=g_environ_getenv(inherited,forwarded[i]);
        if (!entry) continue;
        if (setenv(forwarded[i],entry,1)) fail("forward %s: %s",forwarded[i],strerror(errno));
        add(forwarded_names,json_string(forwarded[i]));
    }
    put(c->plan,"runner_execution",json_pack("{s:O,s:O,s:s,s:o}","environment",env,
        "forwarded_environment_keys",forwarded_names,"umask","0022","resource_limits",process_resource_limits()));
    save_plan(c);
}

static int run_measurement(Case *c,const char *home)
{
    Json *plan=c->plan, *jobs=get(plan,"workloads");
    const char *mode;
    Json *job;
    umask(0022);
    set_workload_environment(c,home);
    json_object_foreach(jobs,mode,job) {
        (void)mode;
        const char *name=string(job,"generator");
        require(*name && !strchr(name,'/') && strcmp(name,".") && strcmp(name,".."),"invalid workload generator");
        g_autofree char *path=g_build_filename(c->opt->build,name,NULL);
        if (access(path,X_OK)) fail("generator %s: %s",path,strerror(errno));
    }
    emit(c,json_pack("{s:s,s:s}","event","scratch","path",c->work));
    c->measurement->run(c);
    return 0;
}

int execute_case(Case *c)
{
    c->work=g_build_filename(case_work_parent(c),"khbench-mmap-XXXXXX",NULL);
    if (!mkdtemp(c->work)) fail("create scratch: %s",strerror(errno));
    /* Some fixture builders need the workload directory to start empty. */
    g_autofree char *home=g_build_filename(case_work_parent(c),"khbench-home-XXXXXX",NULL);
    if (!mkdtemp(home)) {
        int error=errno;
        require(!rmdir(c->work),"remove unused scratch directory");
        fail("create private workload home: %s",strerror(error));
    }
    fflush(NULL);
    pid_t parent=getpid(), child=fork();
    if (!child) {
        setpgid(0,0);
        signal(SIGTERM,SIG_DFL);
        signal(SIGINT,SIG_DFL);
        prctl(PR_SET_PDEATHSIG,SIGKILL);
        if (getppid()!=parent) _exit(1);
        exit(run_measurement(c,home));
    }
    int result=1;
    if (child>0) {
        setpgid(child,child);
        result=wait_child(child,true);
        if (result && result!=77) kill(-child,SIGKILL);
    }
    bool clean=true;
    if (c->measurement->cleanup && !c->measurement->cleanup(c))
        fail("could not release owned benchmark resources in %s",c->work);
    char *rm[]={"/bin/rm","-rf","--",home,NULL};
    int status;
    if (!g_spawn_sync(NULL,rm,NULL,0,NULL,NULL,NULL,NULL,&status,NULL) || status) clean=false;
    GDir *dir=g_dir_open(c->work,0,NULL);
    if (dir) {
        const char *name;
        while ((name=g_dir_read_name(dir))) {
            g_autofree char *path=g_build_filename(c->work,name,NULL);
            if (unlink(path)) clean=false;
        }
        g_dir_close(dir);
    }
    if (rmdir(c->work)) clean=false;
    if (!clean) fail("scratch cleanup failed");
    if (!result) emit(c,json_pack("{s:s,s:b}","event","finished","scratch_removed",1));
    if (result>=128) fail("measurement terminated by signal %d",result-128);
    return result;
}
