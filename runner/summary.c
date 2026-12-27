#include "hb.h"

Json *summarize(const char *path)
{
    FILE *f=fopen(path,"re");
    if (!f) fail("open %s: %s",path,strerror(errno));
    g_autoptr(Json) events=json_object();
    const Measurement *driver=NULL;
    const char *scale=NULL;
    g_autofree char *mode=NULL;
    g_autoptr(Json) reference=NULL;
    bool manifest=false, fault_around=false;
    g_autofree char *locality=NULL;
    Count repetitions=0, min_ms=0, passes=0;
    bool finished=false;
    g_autofree char *skip_reason=NULL;
    g_autofree char *line=NULL;
    size_t size=0;
    while (getline(&line,&size,f)>=0) {
        json_error_t err;
        g_autoptr(Json) row=json_loads(line,JSON_REJECT_DUPLICATES,&err);
        if (!row) fail("%s: invalid JSON row: %s",path,err.text);
        const char *event=string(row,"event");
        if (!strcmp(event,"failed")) fail("cannot summarize failed benchmark: %s",string(row,"reason"));
        if (skip_reason) fail("unexpected %s row after skipped benchmark: %s",event,skip_reason);
        require(!finished,"unexpected row after benchmark finish");
        if (!strcmp(event,"skipped")) {
            skip_reason=g_strdup(string(row,"reason"));
            continue;
        }
        if (!strcmp(event,"finished")) {
            require(json_is_true(json_object_get(row,"scratch_removed")),"incomplete benchmark cleanup");
            finished=true;
            continue;
        }
        if (!strcmp(event,"case")) {
            require(!manifest && !json_object_size(events),"duplicate or late case manifest");
            manifest=true;
            if (!g_strcmp0(json_string_value(json_object_get(row,"id")),
                           "do_fault_around/interactions/contended_pte_holes"))
                put(events,"contended_pte_holes",json_true());
            if (json_object_get(row,"fault_around_evidence_version")) {
                require(integer(row,"fault_around_evidence_version")==1 &&
                        g_str_has_prefix(string(row,"id"),"do_fault_around/"),"unknown fault-around evidence format");
                fault_around=true;
                const char *prefix="do_fault_around/interactions/sparse_dense_";
                if (g_str_has_prefix(string(row,"id"),prefix))
                    locality=g_strdup(string(row,"id")+strlen(prefix));
            }
            if (json_object_get(row,"mapping_sharing")) {
                require(fault_around,"unexpected mapping sharing control");
                json_object_set(events,"mapping_sharing",get(row,"mapping_sharing"));
            }
            if (json_object_get(row,"min_timed_ms")) {
                min_ms=integer(row,"min_timed_ms");
                require(fault_around && min_ms>0 && min_ms<=G_MAXINT,"invalid measurement duration");
            }
            if (json_object_get(row,"passes")) {
                passes=integer(row,"passes");
                require(fault_around && !min_ms && passes>0 && passes<=G_MAXINT,"invalid fixed work");
            }
            if (json_object_get(row,"measurement")) driver=measurement_by_name(string(row,"measurement"));
            if (json_object_get(row,"path_order_version")) {
                require(driver && !strcmp(driver->name,"repeated_exec"),"unexpected executable path order");
                json_object_set(events,"path_order_version",get(row,"path_order_version"));
            }
            if (json_object_get(row,"scale")) {
                scale=case_scale_name(string(row,"scale"));
                require(scale!=NULL,"invalid workload scale in case manifest");
            }
            reference=json_incref(json_object_get(row,"reference_schedule"));
            if (reference)
                require(!g_strcmp0(json_string_value(json_object_get(row,"workload_mode")),"extended"),
                        "reference schedule requires extended mode");
            if (json_object_get(row,"workload_mode")) {
                mode=g_strdup(string(row,"workload_mode"));
                int fixed=workload_mode_passes(mode);
                if (!fixed) {
                    require(scale && json_is_object(reference),"missing extended reference schedule");
                    const char *source=string(reference,"source");
                    require(!strcmp(source,"catalog") || !strcmp(source,"user-config"),
                            "invalid reference schedule source");
                    fixed=profile_passes(get(reference,"passes_by_scale"),scale);
                }
                require(passes && fixed>0 && passes==fixed,
                        "inconsistent workload mode and pass count");
            }
            if (json_object_get(row,"repetitions")) {
                repetitions=integer(row,"repetitions");
                require(repetitions>0 && repetitions<=G_MAXINT,"invalid repetition count");
            }
            continue;
        }
        bool old_control=!driver && (!strcmp(event,"scan") || !strcmp(event,"dispatch") || !strcmp(event,"environment"));
        if (!old_control && !measurement_uses_event(driver,event)) continue;
        if (driver && !strcmp(driver->name,"repeated_exec") && !strcmp(event,"mapping_helper"))
            require(json_object_get(events,"exec_image") && !json_object_get(events,"exec_batch") &&
                    !json_object_get(events,"exec_profile"),"executable mapping helper started after measurement");
        if (!strcmp(event,"exec_batch"))
            require(json_object_get(events,"exec_image") && !json_object_get(events,"exec_profile"),
                    "executable batch outside measurement phase");
        if (!strcmp(event,"cache_scan"))
            require(!json_object_get(events,"cache_profile"),"cache diagnostic before scored scan");
        if (!strcmp(event,"native_scan")) {
            require(!json_object_get(events,"locality_profile"),"locality diagnostic before scored scan");
            Json *job=json_object_get(json_object_get(row,"sparse_dense"),"job");
            require(!g_strcmp0(locality,json_string_value(json_object_get(job,"locality_schedule"))),
                    "locality schedule differs from archived testcase");
        }
        Json *group=json_object_get(events,event);
        if (!group) {
            group=json_array();
            put(events,event,group);
        }
        require(!json_array_append(group,row),"archive measurement event");
    }
    require(!ferror(f),"read measurement rows");
    fclose(f);
    if (skip_reason) {
        Json *report=json_pack("{s:s,s:s}","validity","inapplicable","reason",skip_reason);
        if (scale) put(report,"scale",json_string(scale));
        if (mode) put(report,"workload_mode",json_string(mode));
        if (reference) put(report,"reference_schedule",json_incref(reference));
        return report;
    }
    require(finished,"incomplete benchmark");
    if (!driver) driver=archived_measurement(events);
    if (driver) {
        require(repetitions<=1 || driver->repeatable,"invalid repetition count for archived measurement");
        if (min_ms) put(events,"min_timed_ms",json_integer(min_ms));
        if (locality) put(events,"locality_repetitions",json_integer(repetitions));
        if (passes) {
            require(repetitions>0 && passes<=G_MAXINT/repetitions,"invalid fixed scan count");
            put(events,"passes",json_integer(passes));
        }
        Count scans=repetitions;
        g_autoptr(Json) batches=(min_ms || passes>1) && !json_object_get(events,"pte_pair") && strcmp(driver->name,"repeated_exec")
            ? timed_batches(events,repetitions,min_ms,&scans) : NULL;
        Json *report=driver->summarize(events,scans);
        if (batches) json_object_set(report,"timed_batches",batches);
        if (passes) {
            put(report,"passes",json_integer(passes));
            put(report,"repetitions",json_integer(repetitions));
        }
        if (fault_around) record_fault_around_evidence(report,events);
        record_valid_result(report);
        if (scale) put(report,"scale",json_string(scale));
        if (mode) put(report,"workload_mode",json_string(mode));
        if (reference) put(report,"reference_schedule",json_incref(reference));
        return report;
    }
    fail("no measured samples in archive");
}
