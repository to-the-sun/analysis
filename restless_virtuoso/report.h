/* Reports, collected by the instance itself.
 *
 * The watcher had to rebuild the analyzer's qualifiers from the group buffer,
 * because a separate process can only see what the analyzer leaves in memory.
 * Inside the instance the analyzer hands its own results over: every peak it
 * detects arrives with the qualifiers it scored, each one already snapped
 * (`ms`), its placement before snapping (`orig_ms`) and the score it earned.
 * Nothing here reconstructs them.
 *
 * The module is fed from the rating thread, one call per 100 ms step, and
 * writes a report folder when the instance stops.
 */

#ifndef RESTLESS_REPORT_H
#define RESTLESS_REPORT_H

#include <stddef.h>

#include "../analysis/cumulative_flux.h"

/* Qualifiers kept per detected peak, and peaks kept per member. A 15 s window
   of four bands yields a few hundred peaks; the caps only guard memory. */
#define REPORT_QUALIFIERS 256
#define REPORT_MARKS 20000
#define REPORT_MEMBERS 64

typedef struct {
    double at;          /* when the peak was detected, ms into the report */
    double place;       /* the peak's own buffer time, ms */
    int count;
    struct {
        double ms;      /* where the qualifier snapped to */
        double orig;    /* where it sat before snapping */
        double val;     /* the score analyzer_process_peak gave it */
    } q[REPORT_QUALIFIERS];
} ReportMark;

typedef struct {
    char name[256];
    ReportMark *marks;
    int mark_count, mark_alloc;
} ReportMember;

typedef struct Report Report;

/* Opens a report in `folder` (UTF-8). `kind` is "instrument" or "stems". */
Report *report_open(const char *folder, const char *kind, const char *instance);
void report_close(Report *report);

/* The member a chunk belongs to, created on first use. */
int report_member(Report *report, const char *name);

/* One 100 ms step of the instance's timeline. */
void report_tick(Report *report, double bar, double rating);

/* Everything one analyzer's chunk found, kept as the analyzer reported it.
   `now_ms` is the report clock when the chunk was analyzed. */
void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk, double now_ms);

/* Writes report.html, report_data.js and index.html, then frees the report. */
int report_finish(Report *report);

#endif
