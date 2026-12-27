#include "hb.h"
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/wait.h>

void fixture(const char *path, Count bytes, Count page, bool reuse)
{
    fixture_order(path,bytes,page,reuse,0);
}

void fixture_order(const char *path, Count bytes, Count page, bool reuse, unsigned order)
{
    int fd = open(path,O_WRONLY|O_CLOEXEC|(reuse ? 0 : O_CREAT|O_EXCL),0600);
    if (fd < 0) fail("open fixture %s: %s",path,strerror(errno));
    require(bytes > 0 && !(bytes%page),"fixture must contain whole base pages");
    if (reuse) {
        struct stat s;
        require(!fstat(fd,&s) && s.st_size==bytes,"fixture size changed");
        require(!posix_fadvise(fd,0,bytes,POSIX_FADV_DONTNEED),"drop old fixture cache");
    }
    /* Aligned buffered writes request the allocation size. The reader checks
     * the resulting folios because the filesystem can allocate smaller ones. */
    Count span=1L<<order, chunk=page*span;
    require(!(bytes%chunk),"fixture must contain whole requested folios");
    /* Growing an empty file can split the first large folio on ext4. */
    if (order && !reuse && ftruncate(fd,bytes))
        fail("size fixture %s: %s",path,strerror(errno));
    g_autofree unsigned char *buf = g_malloc0(chunk);
    for (Count p=0; p<bytes/page; p+=span) {
        for (Count j=0; j<span; j++) buf[j*page]=1+(p+j)%251;
        if (write(fd,buf,chunk)!=chunk) fail("write fixture %s: %s",path,strerror(errno));
    }
    if (fsync(fd) || close(fd)) fail("sync fixture %s: %s",path,strerror(errno));
}

Count fixture_checksum(const Json *job, Count pages)
{
    Count stride = integer(job,"stride_pages"), offset = integer(job,"target_offset_pages");
    Count density = integer(job,"pages_per_region"), sum = 0;
    for (Count pos=offset; pos<pages; pos+=stride)
        for (Count i=0; i<density; i++) sum += 1+(pos+i)%251;
    return sum;
}

Json *geometry(Case *c, Count bytes, Count window)
{
    Json *cfg = get(get(c->plan,"workloads"),"sparse");
    Count stride = integer(cfg,"stride_pages"), offset = integer(cfg,"target_offset_pages");
    Count density = integer(cfg,"pages_per_region"), pages = bytes/c->page;
    require(pages>0 && stride>0 && !(pages%stride) && offset>=0 && density>0 && density<=stride-offset,"invalid sparse geometry");
    require(window>0 && !(window&(window-1)) && window<=c->page/8,"invalid fault-around window");
    Count last = -1, faults = 0, present = 0;
    for (Count pos=offset; pos<pages; pos+=stride) {
        Count first_window = MAX(last+1,pos/window);
        last = (pos+density-1)/window;
        for (Count w=first_window; w<=last; w++) {
            faults++;
            present += MIN(window,pages-w*window);
        }
    }
    return json_pack("{s:I,s:I,s:I,s:I}","reads",pages/stride*density,"faults",faults,
                     "present",present,"checksum",fixture_checksum(cfg,pages));
}

Worker worker(Case *c, const char *mode, const char *path, const char *flag)
{
    Json *job = get(get(c->plan,"workloads"),mode);
    const char *name = string(job,"generator");
    require(*name && !strchr(name,'/') && strcmp(name,".") && strcmp(name,".."),"invalid generator name");
    g_autofree char *binary = g_build_filename(c->opt->build,name,NULL);
    g_autofree char *cpu = g_strdup_printf("%" JSON_INTEGER_FORMAT,integer(job,"cpu"));
    Json *readers=json_object_get(job,"reader_cpus");
    g_autoptr(GString) mask=g_string_new(NULL);
    char count[32];
    if (readers) {
        Count unique=integer(get(c->plan,"reader_placement"),"logical_cpus_used");
        for (Count i=0;i<unique;i++)
            g_string_append_printf(mask,"%s%" JSON_INTEGER_FORMAT,i ? "," : "",
                                   json_integer_value(json_array_get(readers,i)));
        snprintf(count,sizeof(count),"%zu",json_array_size(readers));
    }
    char *args[24] = {"taskset","-c",readers ? mask->str : cpu,binary,(char *)mode,(char *)path,NULL};
    g_autofree char *list = NULL, *width = NULL, *residency = NULL;
    size_t next = 6;
    char numbers[4][32], folio_order[32];
    if (!strcmp(mode,"sparse")) {
        bool reference=json_object_get(job,"dense_pattern") || json_object_get(job,"locality_schedule");
        bool tiled=json_object_get(job,"tile_pattern")!=NULL;
        bool placement=json_object_get(job,"page_order")!=NULL;
        bool indexed=tiled || reference || json_object_get(job,"sparse_pattern") ||
                     (placement && json_is_string(get(job,"target_offset_pages")));
        if (!indexed) {
            const char *keys[] = {"stride_pages","target_offset_pages","pages_per_region","seed"};
            for (size_t i=0; i<G_N_ELEMENTS(keys); i++) {
                snprintf(numbers[i],sizeof(numbers[i]),"%" JSON_INTEGER_FORMAT,integer(job,keys[i]));
                args[next++] = numbers[i];
            }
        }
        if (flag) args[next++] = (char *)flag;
        if (!indexed && !g_strcmp0(json_string_value(json_object_get(job,"access_order")),"sequential"))
            args[next++]="--sequential";
        if (json_object_get(job,"pte_layout")) {
            list=g_build_filename(c->work,"pte-mask",NULL);
            args[next++]="--pte-mask";
            args[next++]=list;
        }
        if (indexed || placement) {
            list=g_build_filename(c->work,"page-list",NULL);
            Count window=placement ? integer(get(c->plan,"mapping"),"placement_window_pages") :
                                     integer(job,tiled ? "pages_per_region" : reference ? "reference_window_pages" : "sparse_window_pages");
            width=g_strdup_printf("%" JSON_INTEGER_FORMAT,window);
            args[next++]="--page-list";
            args[next++]=list;
            args[next++]=width;
        }
    } else if (!strcmp(mode,"pressure")) {
        snprintf(numbers[0],sizeof(numbers[0]),"%" JSON_INTEGER_FORMAT,integer(job,"anonymous_bytes"));
        args[5] = numbers[0];
    } else if (flag) args[next++] = (char *)flag;
    if (readers) {
        args[next++]="--parallel";
        args[next++]=count;
        /* taskset passes a set, so also send the ordered CPU list. */
        args[next++]=mask->str;
    }
    if (!strcmp(c->measurement->name,"mapping_cost")) {
        residency=g_build_filename(c->work,"residency-map",NULL);
        args[next++]="--residency-map";
        args[next++]=residency;
        if (json_object_get(job,"folio_order")) {
            snprintf(folio_order,sizeof(folio_order),"%" JSON_INTEGER_FORMAT,integer(job,"folio_order"));
            args[next++]="--folio-order";
            args[next++]=folio_order;
        }
    }
    if (strcmp(mode,"pressure")) {
        args[next++] = "--advice";
        args[next] = (char *)string(get(c->plan,"mapping"),"advice");
    }
    Worker w=spawn_worker(args);
    /* Each reader contributes a timing record and a folio observation. */
    if (readers) w.response_limit+=json_array_size(readers)*512;
    return w;
}

Worker spawn_worker(char **args)
{
    int input;
    Worker w = {0};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async_with_pipes(NULL,args,NULL,G_SPAWN_SEARCH_PATH|G_SPAWN_DO_NOT_REAP_CHILD|G_SPAWN_CLOEXEC_PIPES,
                                  NULL,NULL,&w.pid,&input,&w.output,NULL,&error)) fail("start %s: %s",args[0],error->message);
    w.input = fdopen(input,"w");
    require(w.input != NULL,"open worker input stream");
    w.pending = g_string_new(NULL);
    w.response_limit=1024*1024;
    return w;
}

void send_command(Worker *w, const char *fmt, ...)
{
    va_list ap;
    va_start(ap,fmt);
    int n = vfprintf(w->input,fmt,ap);
    va_end(ap);
    if (n<0 || fputc('\n',w->input)==EOF || fflush(w->input)) fail("send to worker %d: %s",w->pid,strerror(errno));
}

char *worker_line(Worker *w, const char *name, int seconds)
{
    gint64 deadline = g_get_monotonic_time()+(gint64)seconds*G_USEC_PER_SEC;
    for (;;) {
        char *eol = memchr(w->pending->str,'\n',w->pending->len);
        if (eol) {
            size_t len = eol-w->pending->str;
            require(!memchr(w->pending->str,0,len),"NUL in worker response");
            char *line = g_strndup(w->pending->str,len);
            g_string_erase(w->pending,0,len+1);
            return line;
        }
        gint64 us = deadline-g_get_monotonic_time();
        struct pollfd pfd = {.fd=w->output,.events=POLLIN};
        int timeout=seconds<0 ? -1 : (int)CLAMP((us+999)/1000,0,G_MAXINT);
        int rc=poll(&pfd,1,timeout);
        if (rc<0 && errno==EINTR) continue;
        if (rc<=0) fail("waiting for %s from worker %d",name,w->pid);
        char buf[4096];
        ssize_t n = read(w->output,buf,sizeof(buf));
        if (n<=0) fail("worker %d exited before %s",w->pid,name);
        require(w->pending->len+(size_t)n <= w->response_limit,"overlong worker response");
        g_string_append_len(w->pending,buf,n);
    }
}

Json *event(Worker *w, const char *name, int seconds)
{
    g_autofree char *line=worker_line(w,name,seconds);
    json_error_t err;
    Json *data=json_loads(line,JSON_REJECT_DUPLICATES,&err);
    if (!data) fail("invalid worker JSON: %s",err.text);
    if (strcmp(string(data,"event"),name)) fail("expected %s from worker %d, got %s",name,w->pid,string(data,"event"));
    return data;
}

void finish_worker(Worker *w)
{
    fclose(w->input);
    int status;
    gint64 end = g_get_monotonic_time()+30*G_USEC_PER_SEC;
    for (;;) {
        pid_t p = waitpid(w->pid,&status,WNOHANG);
        if (p==w->pid) break;
        if (p<0 || g_get_monotonic_time()>=end) fail("worker %d failed to exit",w->pid);
        g_usleep(1000);
    }
    close(w->output);
    g_string_free(w->pending,TRUE);
    require(WIFEXITED(status) && !WEXITSTATUS(status),"workload generator failed");
}

void stop_worker(Worker *w)
{
    send_command(w,"quit");
    finish_worker(w);
}

Count page_sum(Count pages)
{
    Count rest = pages%251;
    return pages/251*(251*252/2)+rest*(rest+1)/2;
}
