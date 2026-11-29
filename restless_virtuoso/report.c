/* See report.h. The data is what the analyzers reported: qualifiers arrive
   snapped, with their placement before snapping and the score they earned, so
   the file this writes is the analyzer's own account of the session. */

#include "report.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define make_dir(path) _mkdir(path)
#else
#define make_dir(path) mkdir(path, 0777)
#endif

struct Report {
    char folder[1024];
    char kind[32];
    char instance[256];
    ReportMember members[REPORT_MEMBERS];
    int member_count;
    double *bars, *ratings;
    int tick_count, tick_alloc;
    double tolerance;   /* the analyzer's, as the first chunk reported it */
};

static int make_dirs(const char *path)
{
    char copy[1024];
    size_t length = strlen(path);

    if (length >= sizeof copy) return -1;
    memcpy(copy, path, length + 1);
    for (size_t i = 1; i < length; i++) {
        if (copy[i] == '/' || copy[i] == '\\') {
            char held = copy[i];
            copy[i] = 0;
            make_dir(copy);
            copy[i] = held;
        }
    }
    return make_dir(copy);
}

Report *report_open(const char *folder, const char *kind, const char *instance)
{
    Report *report = calloc(1, sizeof *report);

    if (!report) return NULL;
    snprintf(report->folder, sizeof report->folder, "%s", folder);
    snprintf(report->kind, sizeof report->kind, "%s", kind ? kind : "instrument");
    snprintf(report->instance, sizeof report->instance, "%s", instance ? instance : "");
    make_dirs(report->folder);
    return report;
}

void report_close(Report *report)
{
    if (!report) return;
    for (int i = 0; i < report->member_count; i++) free(report->members[i].marks);
    free(report->bars);
    free(report->ratings);
    free(report);
}

int report_member(Report *report, const char *name)
{
    if (!report || !name) return -1;
    for (int i = 0; i < report->member_count; i++) {
        if (!strcmp(report->members[i].name, name)) return i;
    }
    if (report->member_count == REPORT_MEMBERS) return -1;
    snprintf(report->members[report->member_count].name,
             sizeof report->members[report->member_count].name, "%s", name);
    return report->member_count++;
}

void report_tick(Report *report, double bar, double rating)
{
    if (!report) return;
    if (report->tick_count == report->tick_alloc) {
        int grown = report->tick_alloc ? report->tick_alloc * 2 : 4096;
        double *bars = realloc(report->bars, (size_t)grown * sizeof *bars);
        double *ratings;

        if (!bars) return;
        report->bars = bars;
        ratings = realloc(report->ratings, (size_t)grown * sizeof *ratings);
        if (!ratings) return;
        report->ratings = ratings;
        report->tick_alloc = grown;
    }
    report->bars[report->tick_count] = bar;
    report->ratings[report->tick_count] = rating;
    report->tick_count++;
}

void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk, double now_ms)
{
    ReportMember *held;

    if (!report || !chunk || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    report->tolerance = chunk->tolerance;

    for (int p = 0; p < chunk->peak_list.num_peaks; p++) {
        const PeakResult *peak = &chunk->peak_list.peaks[p];
        ReportMark *mark;

        if (held->mark_count == REPORT_MARKS) break;
        if (held->mark_count == held->mark_alloc) {
            int grown = held->mark_alloc ? held->mark_alloc * 2 : 256;
            ReportMark *bigger = realloc(held->marks, (size_t)grown * sizeof *bigger);

            if (!bigger) return;
            held->marks = bigger;
            held->mark_alloc = grown;
        }
        mark = &held->marks[held->mark_count++];
        mark->at = now_ms;
        mark->place = peak->time;
        mark->count = peak->num_qualifiers < REPORT_QUALIFIERS
                          ? peak->num_qualifiers : REPORT_QUALIFIERS;
        for (int q = 0; q < mark->count; q++) {
            mark->q[q].ms = peak->qualifiers[q].ms;
            mark->q[q].orig = peak->qualifiers[q].orig_ms;
            mark->q[q].val = peak->qualifiers[q].val;
        }
    }
}

static void write_number(FILE *file, double value)
{
    fprintf(file, "%.4f", value);
}

int report_finish(Report *report)
{
    char path[1200];

    if (!report) return -1;

    snprintf(path, sizeof path, "%s/report_data.js", report->folder);
    FILE *file = fopen(path, "wb");
    if (!file) {
        report_close(report);
        return -1;
    }

    fprintf(file, "window.reportData={\"kind\":\"%s\",\"instance\":\"%s\",\"tolerance_ms\":",
            report->kind, report->instance);
    write_number(file, report->tolerance);
    fprintf(file, ",\"members\":[");
    for (int m = 0; m < report->member_count; m++) {
        const ReportMember *member = &report->members[m];

        fprintf(file, "%s{\"name\":\"%s\",\"marks\":[", m ? "," : "", member->name);
        for (int i = 0; i < member->mark_count; i++) {
            const ReportMark *mark = &member->marks[i];

            fprintf(file, "%s{\"at\":", i ? "," : "");
            write_number(file, mark->at);
            fprintf(file, ",\"place\":");
            write_number(file, mark->place);
            fprintf(file, ",\"qualifiers\":[");
            for (int q = 0; q < mark->count; q++) {
                fprintf(file, "%s{\"ms\":", q ? "," : "");
                write_number(file, mark->q[q].ms);
                fprintf(file, ",\"orig_ms\":");
                write_number(file, mark->q[q].orig);
                fprintf(file, ",\"val\":%.6f}", mark->q[q].val);
            }
            fprintf(file, "]}");
        }
        fprintf(file, "]}");
    }
    fprintf(file, "],\"bar\":[");
    for (int i = 0; i < report->tick_count; i++) {
        if (i) fputc(',', file);
        write_number(file, report->bars[i]);
    }
    fprintf(file, "],\"rating\":[");
    for (int i = 0; i < report->tick_count; i++) {
        if (i) fputc(',', file);
        write_number(file, report->ratings[i]);
    }
    fprintf(file, "]};");
    fclose(file);

    return report_close(report), 0;
}
