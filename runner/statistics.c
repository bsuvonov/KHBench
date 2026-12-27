#include "hb.h"
#include <math.h>

static void format_stat(char *out,const Json *v)
{
    if (!json_is_number(v)) { strcpy(out,"--"); return; }
    double value=json_number_value(v);
    g_ascii_formatd(out,G_ASCII_DTOSTR_BUF_SIZE,
                    fabs(value)<=0x1p53 && value==trunc(value) ? "%.0f" : "%.7g",value);
}

void print_metric_statistics(const Json *stats)
{
    puts("  Metric                                     Median       Sample SD    n");
    const char *key;
    Json *entry;
    json_object_foreach((Json *)stats,key,entry) {
        char med[G_ASCII_DTOSTR_BUF_SIZE],sd[G_ASCII_DTOSTR_BUF_SIZE];
        format_stat(med,get(entry,"median"));
        format_stat(sd,get(entry,"sample_stddev"));
        printf("  %-38s %12s %15s %4"JSON_INTEGER_FORMAT,key,med,sd,integer(entry,"n"));
        if (json_object_get(entry,"mean")) {
            char mean[G_ASCII_DTOSTR_BUF_SIZE];
            format_stat(mean,get(entry,"mean"));
            printf("  mean %s",mean);
        }
        if (json_object_get(entry,"min")) {
            char low[G_ASCII_DTOSTR_BUF_SIZE],high[G_ASCII_DTOSTR_BUF_SIZE];
            format_stat(low,get(entry,"min"));
            format_stat(high,get(entry,"max"));
            printf("  range [%s, %s]",low,high);
        }
        putchar('\n');
    }
}

static int compare_real(const void *a,const void *b)
{
    double x=*(const double *)a,y=*(const double *)b;
    return (x>y)-(x<y);
}

double median(GArray *a)
{
    require(a->len,"empty sample");
    g_array_sort(a,compare_real);
    return (g_array_index(a,double,(a->len-1)/2)+g_array_index(a,double,a->len/2))/2;
}

const char *repetition_status(Count total, Count exercised, Count unverified)
{
    if (exercised==total) return "exercised";
    if (exercised) return "partially_exercised";
    return unverified ? "unverified" : "not_exercised";
}

typedef enum { BASIC_STATS, RANGE_STATS, MEAN_RANGE_STATS } StatsFormat;

static Json *metric_statistics(const Json *samples, const char *const *metrics, size_t count, StatsFormat format)
{
    Json *stats=json_object();
    for (size_t k=0; k<count; k++) {
        g_autoptr(GArray) values=g_array_new(FALSE,FALSE,sizeof(double));
        double mean=0, squares=0;
        size_t i;
        Json *sample;
        json_array_foreach(samples,i,sample) {
            Json *v=get(sample,metrics[k]);
            if (json_is_null(v)) continue;
            double value=numeric(sample,metrics[k]);
            g_array_append_val(values,value);
            double delta=value-mean;
            mean+=delta/values->len;
            squares+=delta*(value-mean);
        }
        Json *entry=json_object();
        put(entry,"n",json_integer(values->len));
        put(entry,"median",values->len ? json_real(median(values)) : json_null());
        put(entry,"sample_stddev",values->len>1 ? json_real(sqrt(MAX(0.0,squares)/(values->len-1))) : json_null());
        if (format==MEAN_RANGE_STATS)
            put(entry,"mean",values->len ? json_real(mean) : json_null());
        if (format!=BASIC_STATS) {
            /* median() has already sorted the measured values. */
            put(entry,"min",values->len ? json_real(g_array_index(values,double,0)) : json_null());
            put(entry,"max",values->len ? json_real(g_array_index(values,double,values->len-1)) : json_null());
        }
        put(stats,metrics[k],entry);
    }
    return stats;
}

Json *repetition_statistics(const Json *samples, const char *const *metrics, size_t count)
{
    return metric_statistics(samples,metrics,count,BASIC_STATS);
}

Json *repetition_statistics_with_range(const Json *samples, const char *const *metrics, size_t count)
{
    return metric_statistics(samples,metrics,count,RANGE_STATS);
}

Json *repetition_statistics_with_mean_and_range(const Json *samples, const char *const *metrics, size_t count)
{
    return metric_statistics(samples,metrics,count,MEAN_RANGE_STATS);
}
