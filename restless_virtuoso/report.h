/* The session's reports, written by the instance itself.
 *
 * The analyzers hand over every peak they detect with the qualifiers they scored,
 * each already snapped, with its placement before snapping and the score it earned.
 * This keeps those verbatim and records what the instance played, so a report is
 * the running code's own account of the session rather than a reconstruction of it.
 */

#ifndef RESTLESS_REPORT_H
#define RESTLESS_REPORT_H

#include <wchar.h>

#include "../analysis/cumulative_flux.h"

#define REPORT_SNAPSHOTS 300        /* one a second for five minutes, then wider apart */
#define REPORT_MARKS 20000
#define REPORT_MEMBERS 64

typedef struct {
    double key;     /* the peak's moment on the analyzer's own clock, so it is one mark */
    double at;      /* when the qualifier happened, ms into the recording */
    double ms;      /* where it snapped to */
    double orig;    /* where it sat before snapping */
    double val;     /* the score analyzer_process_peak gave it */
} ReportMark;

typedef struct Report Report;

/* Keeps the session's report on the song it is inside, opening it on the first block.
   `base` is the folder that song's instance handed over, and nothing while none is
   playing: the folder is made the first time a song is known, or beside the program
   once the session has played none for a minute, and the run's log is copied in
   beside the reports. */
Report *report_session(Report *report, const wchar_t *base, int stems, int rate);

/* The member a chunk or take belongs to, created on first use. A member can be named
   for the track it is playing rather than by name. */
int report_member(Report *report, const char *name);
int report_member_file(Report *report, const wchar_t *file);

/* Mono samples of a member's audio as it played, at its own rate. */
void report_take(Report *report, int member, const float *samples, int frames, int rate);

/* The take's palette already holds a member's audio as it played, so the report follows
   its clock and plays that file instead of recording a copy of it. */
void report_palette(Report *report, int member, const wchar_t *file);

/* The audio a track played between two of its own frames, downmixed; `last` before
   `first` is the wrap at the end of the file. */
void report_take_track(Report *report, int member, const float *samples, unsigned channels,
                       unsigned long long frames, long long first, long long last, int rate);

/* Everything one analyzer's chunk found, kept as the analyzer reported it. `end_ms` is
   where the analyzer's own clock ends and `len` how many samples the analyzer's buffer
   holds; the member's marks are placed on its take, so a loop that has fallen behind
   still puts them where their audio is. */
void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk, double end_ms,
                  int len);

/* The recording's timeline at this pass of the loop, and every tenth pass the average
   lag buffer as it stands. */
void report_tick(Report *report, double bar, double rating, const double *lag, int len);

/* Writes the reports, closes the takes and frees the report. */
int report_finish(Report *report);

#endif
