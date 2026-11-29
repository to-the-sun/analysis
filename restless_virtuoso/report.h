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
    double key;     /* the peak's moment on the analyzer's own clock, so it is one mark */
    double at;      /* when the peak happened, ms into the recording */
    double ms;      /* where it snapped to */
    double orig;    /* where it sat before snapping */
    double val;     /* the score analyzer_process_peak gave it */
} ReportMark;

typedef struct Report Report;

Report *report_open(const char *folder, const char *kind, const char *instance, int rate);
void report_close(Report *report);

/* The member a chunk or take belongs to, created on first use. */
int report_member(Report *report, const char *name);

/* The instance's timeline at `at_ms` into the recording, which the loop can fall
   behind; the steps it skipped keep the value they last had. */
void report_tick(Report *report, double bar, double rating, double at_ms);

/* The shared buffer as it stands, for the snapshot the history view shows. */
void report_snapshot(Report *report, const double *values, const double *lag, int len,
                     double at_ms);

/* Everything one analyzer's chunk found, kept as the analyzer reported it. `now_ms`
   is where the audio reached and `end_ms` where the analyzer's own clock ends, so a
   loop that has fallen behind still places its marks on the recording's timeline. */
void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk,
                  double now_ms, double end_ms);

/* Mono samples of a member's audio as it played, at its own rate. */
void report_take(Report *report, int member, const float *samples, int frames, int rate);

/* Writes the reports, closes the takes and frees the report. */
int report_finish(Report *report);

#endif
