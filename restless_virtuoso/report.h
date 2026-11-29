/* The session's reports, written by the instance itself.
 *
 * The analyzers hand over every peak they detect with the qualifiers they scored,
 * each already snapped, with its placement before snapping and the score it earned.
 * This keeps those verbatim and records what the instance played, so a report is
 * the running code's own account of the session rather than a reconstruction of it.
 */

#ifndef RESTLESS_REPORT_H
#define RESTLESS_REPORT_H

#include "../analysis/cumulative_flux.h"

#define REPORT_SNAPSHOTS 300        /* one a second for five minutes, then wider apart */
#define REPORT_MARKS 20000
#define REPORT_MEMBERS 64

typedef struct {
    double at;      /* when the peak happened, ms into the session */
    double ms;      /* where it snapped to */
    double orig;    /* where it sat before snapping */
    double val;     /* the score analyzer_process_peak gave it */
} ReportMark;

typedef struct Report Report;

Report *report_open(const char *folder, const char *kind, const char *instance, int rate);
void report_close(Report *report);

/* The member a chunk or take belongs to, created on first use. */
int report_member(Report *report, const char *name);

/* One 100 ms step of the instance's timeline. */
void report_tick(Report *report, double bar, double rating);

/* The shared buffer as it stands, for the snapshot the history view shows. */
void report_snapshot(Report *report, const double *values, const double *lag, int len);

/* Everything one analyzer's chunk found, kept as the analyzer reported it. */
void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk);

/* Mono samples of a member's audio as it played. */
void report_take(Report *report, int member, const float *samples, int frames);

typedef struct {
    int members, ticks, written, failed;
} ReportStats;

ReportStats report_stats(const Report *report);

/* Writes what the session holds so far, leaving the takes open. */
void report_flush(Report *report);

/* Writes the reports, closes the takes and frees the report. */
int report_finish(Report *report);

#endif
