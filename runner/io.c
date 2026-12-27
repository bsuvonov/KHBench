#include "hb.h"
#include <fcntl.h>
#include <stdarg.h>
#include <sys/wait.h>

FILE *error_rows;
static Json *pending_row;

/* A measurement can fail while deriving totals from raw evidence. Preserve
 * that evidence on the error path without writing successful rows twice. */
void retain_until_emit(Json *row)
{
    require(!pending_row,"previous measurement has not been emitted");
    pending_row=json_incref(row);
}

void fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_autofree char *message = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    fprintf(stderr, "khbench: %s\n", message);
    if (error_rows) {
        if (pending_row) {
            json_dumpf(pending_row, error_rows, JSON_COMPACT);
            fputc('\n', error_rows);
        }
        g_autoptr(Json) row = json_pack("{s:s,s:s}", "event", "failed", "reason", message);
        json_dumpf(row, error_rows, JSON_COMPACT);
        fputc('\n', error_rows);
        fflush(error_rows);
    }
    exit(1);
}

void require(bool ok, const char *message)
{
    if (!ok) fail("%s", message);
}

void emit(Case *c, Json *owned)
{
    g_autoptr(Json) row = owned;
    if (pending_row==row) g_clear_pointer(&pending_row,json_decref);
    if (!row || json_dumpf(row, c->rows, JSON_COMPACT) || fputc('\n', c->rows) == EOF || fflush(c->rows))
        fail("writing measurement: %s", strerror(errno));
}

Json *get(const Json *o, const char *key)
{
    Json *v = json_object_get(o, key);
    if (!v) fail("missing field '%s'", key);
    return v;
}

Count integer(const Json *o, const char *key)
{
    Json *v = get(o, key);
    if (!json_is_integer(v)) fail("expected integer for '%s'", key);
    return json_integer_value(v);
}

double numeric(const Json *o, const char *key)
{
    Json *v = get(o, key);
    if (!json_is_number(v)) fail("expected number for '%s'", key);
    return json_number_value(v);
}

const char *string(const Json *o, const char *key)
{
    const char *s = json_string_value(get(o, key));
    if (!s) fail("expected string for '%s'", key);
    return s;
}

void put(Json *o, const char *key, Json *owned)
{
    if (json_object_set_new(o, key, owned)) fail("writing field '%s'", key);
}

void add(Json *a, Json *owned)
{
    require(!json_array_append_new(a, owned), "appending array element");
}

char *slurp(const char *path)
{
    char *text;
    g_autoptr(GError) error = NULL;
    if (!g_file_get_contents(path, &text, NULL, &error)) fail("%s", error->message);
    return text;
}

char *read_optional(const char *path)
{
    char *text = NULL;
    return g_file_get_contents(path, &text, NULL, NULL) ? g_strstrip(text) : NULL;
}

static bool parse_count(const char *text, Count *value)
{
    if (!text) return false;
    if (!strcmp(text,"Y") || !strcmp(text,"N")) {
        *value=!strcmp(text,"Y");
        return true;
    }
    char *end;
    errno = 0;
    Count n = g_ascii_strtoll(text, &end, 0);
    if (end==text || *end || errno) return false;
    *value=n;
    return true;
}

bool try_read_count(const char *path, Count *value)
{
    g_autofree char *text=read_optional(path);
    return parse_count(text,value);
}

Count read_count(const char *path)
{
    g_autofree char *text=slurp(path);
    Count value;
    if (!parse_count(g_strstrip(text),&value)) fail("invalid counter in %s",path);
    return value;
}

void write_text(const char *path, const char *data)
{
    g_autoptr(GError) error = NULL;
    if (!g_file_set_contents(path, data, -1, &error)) fail("%s", error->message);
}

/* realpath() resolves existing symlinks. Resolve the nearest existing ancestor
 * as well, so an output path that does not exist yet is checked the same way. */
static char *resolve_path(const char *path, unsigned links)
{
    if (links > 40) fail("too many symlinks in %s", path);
    char *real = realpath(path, NULL);
    if (real) return real;
    if (errno != ENOENT) fail("resolve %s: %s", path, strerror(errno));
    g_autofree char *parent = g_path_get_dirname(path);
    g_autofree char *name = g_path_get_basename(path);
    g_autofree char *base = resolve_path(parent, links);
    g_autofree char *target = g_file_read_link(path, NULL);
    if (target) {
        g_autofree char *next = g_path_is_absolute(target) ? g_strdup(target) : g_build_filename(base, target, NULL);
        return resolve_path(next, links + 1);
    }
    return g_canonicalize_filename(name, base);
}

char *absolute_path(const char *path)
{
    return resolve_path(path, 0);
}

char *command_output(char **argv)
{
    char *out = NULL;
    int status = 0;
    g_autoptr(GError) error = NULL;
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, &out, NULL, &status, &error))
        fail("%s: %s", argv[0], error->message);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) fail("%s failed (wait status %d)", argv[0], status);
    return g_strstrip(out);
}

char *cgroup_path(void)
{
    g_autofree char *text = read_optional("/proc/self/cgroup");
    g_auto(GStrv) lines = g_strsplit(text ? text : "", "\n", -1);
    for (char **p = lines; *p; p++) {
        if (!g_str_has_prefix(*p,"0::/")) continue;
        g_autofree char *path = g_canonicalize_filename(*p + 3,"/");
        return g_build_filename("/sys/fs/cgroup",path + 1,NULL);
    }
    return g_strdup("/sys/fs/cgroup");
}

Json *parse_counters(const char *text)
{
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    Json *out = json_object();
    for (char **p = lines; *p; p++) {
        char key[128];
        long long n;
        if (sscanf(*p, "%127s %lld", key, &n) == 2) {
            size_t last = strlen(key) - 1;
            if (key[last] == ':') key[last] = 0;
            put(out, key, json_integer(n));
        }
    }
    return out;
}

Json *counters(const char *dir, const char *file)
{
    g_autofree char *path = g_build_filename(dir, file, NULL);
    g_autofree char *buf = slurp(path);
    return parse_counters(buf);
}

char *sha256(const void *data, size_t length)
{
    return g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, length);
}

void save_json(const char *path, Json *value)
{
    g_autofree char *text = json_dumps(value, JSON_INDENT(2));
    require(text != NULL, "serialize JSON");
    g_autofree char *line = g_strconcat(text, "\n", NULL);
    write_text(path, line);
}
