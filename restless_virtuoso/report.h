/* The session's reports, written by the instance itself.
 *
 * Every member hands over its own reading each tick: the score curve, its segment,
 * its rating and its correlation curve, and the report keeps them on the member's
 * own take. Nothing is recomputed here: a report is the running code's own account
 * of the session rather than a reconstruction of it.
 */

#ifndef RESTLESS_REPORT_H
#define RESTLESS_REPORT_H

#include <wchar.h>

#include "../analysis/selfsimilarity.h"

#define REPORT_SNAPSHOTS 300        /* one a second for five minutes, then wider apart */
#define REPORT_MEMBERS 64

typedef struct Report Report;

/* Keeps the session's report on the song it is inside, opening it on the first block.
   `song` is the take's own folder and `base` the folder of the song it jams into, and
   nothing while none is playing: the folder is made the first time a song is known, or
   beside the program once the session has played none for a minute, and the run's log
   is copied in beside the reports. */
Report *report_session(Report *report, const wchar_t *song, const wchar_t *base, int stems,
                       int rate);

/* 1 when the report is already on another song than the one `song` or `base` names, so
   the caller can hand over what the report still needs before it is finished. */
int report_song_changed(Report *report, const wchar_t *song, const wchar_t *base);

/* The member a track belongs to, created on first use. A member can be named
   for the track it is playing rather than by name. */
int report_member(Report *report, const char *name);
int report_member_file(Report *report, const wchar_t *file);

/* The member the instance's own take is written to, and the member a copy of a track is:
   an instrument instance reports only the take it plays, so its copies have none. */
int report_own(Report *report);
int report_copy(Report *report, const wchar_t *file);

/* Mono samples of a member's audio as it played, at its own rate. */
void report_take(Report *report, int member, const float *samples, int frames, int rate);

/* The audio a track played between two of its own frames, downmixed; `last` before
   `first` is the wrap at the end of the file. */
void report_take_track(Report *report, int member, const float *samples, unsigned channels,
                       unsigned long long frames, long long first, long long last, int rate);

/* One member's reading at this tick, with its histogram as it stands. */
void report_tick(Report *report, int member, const SsReading *reading, const int *histogram,
                 int len);

/* The member's last twelve seconds, row by row, each row as long as its lag reaches. */
void report_matrix(Report *report, int member, const float *matrix, int rows);

/* Writes the reports, closes the takes and frees the report. */
int report_finish(Report *report);

#endif
