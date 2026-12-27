#pragma once
#define _GNU_SOURCE
#include <errno.h>
#include <glib.h>
#include <inttypes.h>
#include <jansson.h>
#include <stdbool.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

typedef json_t Json;
typedef json_int_t Count;
G_DEFINE_AUTOPTR_CLEANUP_FUNC(Json, json_decref)

typedef struct {
    const char *root, *build, *scratch, *output;
    const char *config_path, *workload, *scale, *workload_mode;
    Json *parameters, *case_filters;
    bool preview, mapping_sharing_sweep;
    unsigned repetitions, passes, min_timed_ms;
} Options;

typedef struct Measurement Measurement;

typedef struct {
    const Options *opt;
    const Measurement *measurement;
    char *dir, *work;
    FILE *rows;
    Json *plan;
    Count page, native;
    unsigned passes;
    Count timed_ns;
    unsigned completed_batches;
} Case;

typedef struct { const char *flag, *path; } Parameter;
enum { PARAMETER_OPTION = 256 };

struct Measurement {
    const char *name;
    bool repeatable;
    bool diskless; /* Needs only an empty working directory beside the run records. */
    void (*normalize)(Json *plan,const Json *config,const Json *args); /* Before saving case.yaml. */
    void (*resolve)(Case *, Json *host);
    void (*run)(Case *);
    bool (*cleanup)(Case *); /* Parent-side recovery for external fixture resources. */
    /* The first event identifies this protocol in archives predating the manifest. */
    const char *const *events;
    Json *(*summarize)(const Json *events, Count repetitions);
    void (*print)(const char *name, const Json *report);
    bool prints_batches; /* The measurement prints its own per-batch breakdown. */
    const Parameter *parameters;
};

static inline const char *case_work_parent(const Case *c)
{
    return c->measurement->diskless ? c->dir : c->opt->scratch;
}

/* The ELF linker collects one descriptor pointer from each measurement module. */
#define REGISTER_MEASUREMENT(driver) \
    static const Measurement *const registration_##driver \
        __attribute__((used,section("hb_measurements"))) = &(driver)
const Measurement *measurement_by_name(const char *name);
bool former_case_matches(const Json *spec,const char *name,const char *requested);
const Measurement *archived_measurement(const Json *events);
bool measurement_uses_event(const Measurement *driver, const char *event);
bool filter_catalog_cases(const char *root,const char *heuristic,Json *filters,GHashTable *cases);
void add_parameter_options(GArray *options);
void print_parameter_options(FILE *out,GHashTable *installed);
void apply_case_parameters(const Measurement *driver, Json *plan, const Json *config,
                           const Json *arguments, const char *scale);
void pin_repeated_exec_config(Json *config,const Options *opt,const char *raw);
extern const char *const case_scales[3];
bool uses_scale_override(const Measurement *,const Json *,const Json *,const Json *);
const char *case_scale_name(const char *name);
int workload_mode_passes(const char *mode);
Count profile_passes(const Json *profiles,const char *scale);


void fail(const char *fmt, ...) G_GNUC_PRINTF(1, 2) G_GNUC_NORETURN;
void require(bool ok, const char *message);
extern FILE *error_rows;
void retain_until_emit(Json *row);
void emit(Case *c, Json *owned);
Count pass_seed(Count seed, Count index);
bool scan_pending(const Case *c, unsigned done);
void account_scan(Case *c, const Json *row);
Json *timed_batches(const Json *events, Count repetitions, Count ms, Count *scans);
void print_batches(const char *name, const Json *batches);
Json *get(const Json *o, const char *key);
Count integer(const Json *o, const char *key);
double numeric(const Json *o, const char *key);
const char *string(const Json *o, const char *key);
void put(Json *o, const char *key, Json *owned);
void add(Json *a, Json *owned);
char *slurp(const char *path);
char *read_optional(const char *path);
Count read_count(const char *path);
bool try_read_count(const char *path, Count *value);
void write_text(const char *path, const char *data);
char *absolute_path(const char *path);
char *command_output(char **argv);
char *cgroup_path(void);
Json *parse_counters(const char *text);
Json *counters(const char *dir, const char *file);
char *sha256(const void *data, size_t length);
Json *parse_yaml(const char *data, size_t size);
char *dump_yaml(const Json *value);
void save_plan(const Case *c);
void save_json(const char *path, Json *value);
void record_provenance(Case *c,Json *host);
Json *host_resources(const char *scratch);
Json *limit_value(rlim_t n);
Json *process_resource_limits(void);
void discover_memory(Json *host);
Count scratch_free_bytes(const char *scratch);
Count capacity(const char *s);
Count fraction(Count bytes, const Json *obj, const char *key, Count alignment);
void resolve_mmap(Case *c, Json *host);
void resolve_mapping_readers(Case *c, Json *host);
void check_mapping_placement(const Json *first, Count readers);
Json *mapping_reclaim_snapshot(void);
void applicability(Case *c, const char *status, const char *reason);
int execute_case(Case *c);
int wait_child(pid_t pid, bool group);
extern volatile sig_atomic_t interrupted;
Json *summarize(const char *rows_path);
double median(GArray *values);
typedef struct { int observed, qualified; } Qualification;  /* -1 means unavailable. */
Count minimum_event_percent(const Json *settings);
Count minimum_events(const Json *settings,Count fallback);
const char *record_qualification(Json *trial,Qualification evidence);
const char *record_normal_qualification(Json *trial,Qualification q);
void record_fault_around_evidence(Json *report,const Json *events);
void record_valid_result(Json *report);
void summarize_observations(Json *report,Json *rows,const char *field);
void summarize_qualification(Json *summary,const Json *trials);
const char *repetition_status(Count total, Count exercised, Count unverified);
Json *repetition_statistics(const Json *samples, const char *const *metrics, size_t count);
Json *repetition_statistics_with_range(const Json *samples, const char *const *metrics, size_t count);
Json *repetition_statistics_with_mean_and_range(const Json *samples, const char *const *metrics, size_t count);
void print_metric_statistics(const Json *stats);

typedef struct {
    pid_t pid;
    FILE *input;
    int output;
    GString *pending;
    size_t response_limit;
} Worker;
Worker worker(Case *c, const char *mode, const char *path, const char *flag);
Worker spawn_worker(char **args);
char *worker_line(Worker *w, const char *name, int seconds);
void finish_worker(Worker *w);
void send_command(Worker *w, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
Json *event(Worker *w, const char *name, int seconds);
void stop_worker(Worker *w);
void resolve_mapping_sharing(Case *c);
bool supports_mapping_sharing(const Measurement *driver,const Json *plan);
void default_mapping_sharing(Case *c,const Json *config);
Worker start_mapping_helper(Case *c,const char *path,Count pages);
Worker start_mapping_helper_prefix(Case *c,const char *path,Count pages,Count checksum);
Json *mapping_helper_snapshot(Worker *helper,Count bytes);
void check_mapping_sharing(Json *report,const Json *events);
void fixture(const char *path, Count bytes, Count page, bool reuse);
void fixture_order(const char *path, Count bytes, Count page, bool reuse, unsigned order);
Count fixture_checksum(const Json *job, Count pages);
void resolve_placement(Case *c, Json *job);
Json *prepare_placement(Case *c, const Json *job, Count pages);
void qualify_placement(Json *result, const Json *scan, const Json *shape, const char *status);
void resolve_dense_windows(Case *c, const Json *job);
Json *prepare_dense_windows(Case *c, const Json *job, Count pages);
void check_dense_windows(const Json *scan, const Json *coverage);
void resolve_sparse_dense(Case *c,const Json *job);
Json *prepare_sparse_dense(Case *c,const Json *job,Count pages);
void check_sparse_dense(const Json *scan);
Json *summarize_locality_profiles(const Json *profiles,bool balanced);
bool resolve_tile_geometry(Case *c, Json *job, Count budget, Json *reasons);
void resolve_normal_tiles(Case *c, const Json *job);
Json *prepare_normal_tiles(Case *c, const Json *job, Count pages);
void check_normal_tiles(const Json *scan, const Json *shape);
void resolve_partial_windows(Case *c,const Json *job);
bool scheduled_holes(const Json *job);
void select_hole_count(Json *job,Count pass);
Json *hole_statistics(Json *scans,Json *measurements);
Json *prepare_partial_windows(Case *c,const Json *job,Count pages);
void check_partial_windows(const Json *scan,const Json *shape);
void resolve_sparse_windows(Case *c, const Json *job);
Json *prepare_sparse_windows(Case *c, const Json *job, Count pages);
void qualify_sparse_windows(Json *result, const Json *scan, const Json *shape, const char *status);
Count page_sum(Count pages);
Json *geometry(Case *c, Count bytes, Count window);
