#include "hb.h"

Count minimum_events(const Json *settings,Count fallback)
{
    if (!json_object_get(settings,"minimum_events")) return fallback;
    Count value=integer(settings,"minimum_events");
    require(value>=1 && value<=G_MAXINT,"minimum_events must be a positive 32-bit integer");
    return value;
}

Count minimum_event_percent(const Json *settings)
{
    Count pct=json_object_get(settings,"minimum_event_percent") ? integer(settings,"minimum_event_percent") : 1;
    require(pct>=0 && pct<=100,"minimum_event_percent must be between 0 and 100");
    return pct;
}

const char *record_qualification(Json *trial,Qualification q)
{
    put(trial,"mechanism_observed",q.observed<0 ? json_null() : json_boolean(q.observed));
    put(trial,"anomaly_qualified",q.qualified<0 ? json_null() : json_boolean(q.qualified));
    return q.qualified<0 ? "unverified" : q.qualified ? "exercised" : "not_exercised";
}

const char *record_normal_qualification(Json *trial,Qualification q)
{
    const char *status=record_qualification(trial,q);
    put(trial,"normal_case_observed",json_incref(get(trial,"anomaly_qualified")));
    put(trial,"anomaly_qualified",q.qualified>0 ? json_false() : json_null());
    put(trial,"anomaly_observed",json_incref(get(trial,"anomaly_qualified")));
    return status;
}

/* Each aggregate answers whether all repetitions met the criterion. */
void summarize_qualification(Json *summary,const Json *trials)
{
    const char *const fields[]={"mechanism_observed","anomaly_qualified","normal_case_observed"};
    bool normal=json_object_get(json_array_get(trials,0),"normal_case_observed")!=NULL;
    if (normal) put(summary,"classification",json_string("normal_control"));
    for (size_t k=0;k<(normal?G_N_ELEMENTS(fields):2);k++) {
        size_t i,positive=0,negative=0;
        Json *trial;
        json_array_foreach((Json *)trials,i,trial) {
            Json *v=get(trial,fields[k]);
            positive+=json_is_true(v);
            negative+=json_is_false(v);
        }
        put(summary,fields[k],negative ? json_false() : positive==json_array_size(trials) ? json_true() : json_null());
    }
}

/* A driver reports what it can observe. Missing evidence stays unknown. The
 * legacy status strings describe the anomaly criteria, never run validity. */
static Json *anomaly_evidence(const Json *trial)
{
    Json *qualified=json_object_get(trial,"anomaly_qualified");
    if (qualified) return qualified;
    const char *status=json_string_value(json_object_get(trial,"status"));
    if (!g_strcmp0(status,"exercised")) return json_true();
    if (!g_strcmp0(status,"not_exercised")) return json_false();
    return json_null();
}

void summarize_observations(Json *report,Json *rows,const char *field)
{
    Count yes=0,no=0,unknown=0;
    Json *row; size_t i;
    json_array_foreach(rows,i,row) {
        Json *value=json_object_get(row,field);
        if (!value) value=!strcmp(field,"anomaly_observed") ? anomaly_evidence(row) : json_null();
        require(json_is_boolean(value) || json_is_null(value),"invalid observation state");
        json_object_set(row,field,value);
        if (json_is_true(value)) yes++;
        else if (json_is_false(value)) no++;
        else unknown++;
    }
    put(report,field,json_pack("{s:I,s:I,s:I}","yes",yes,"no",no,"unknown",unknown));
}

void record_valid_result(Json *report)
{
    if (!json_is_object(report)) return;
    put(report,"validity",json_string("valid"));
    Json *rows=NULL;
    const char *const lists[]={"replays","trials","individual","measurements"};
    for (size_t i=0;i<G_N_ELEMENTS(lists) && !rows;i++) rows=json_object_get(report,lists[i]);
    if (!json_is_array(rows)) return;
    summarize_observations(report,rows,"heuristic_exercised");
    summarize_observations(report,rows,"anomaly_observed");
}
