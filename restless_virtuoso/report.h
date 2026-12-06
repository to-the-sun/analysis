/* The session's reports, written by the instance itself.
 *
 * Every member hands over its own reading each tick: the score curve, its histogram,
 * its segment, its rating and its correlation curve, and the report keeps them on the
 * member's own take. Nothing is recomputed here: a report is the running code's own account
 * of the session rather than a reconstruction of it.
 */

#ifndef RESTLESS_REPORT_H
#define RESTLESS_REPORT_H

#include <wchar.h>

#include "../analysis/selfsimilarity.h"

#define REPORT_SNAPSHOTS 300        /* one a second for five minutes, then wider apart */

typedef struct Report Report;

/* Keeps the session's report on the song it is inside, opening it on the first block.
   `song` is the take's own folder and `base` the folder of the song it jams into, and
   nothing while none is playing: the folder is made the first time a song is known, or
   beside the program once the session has played none for a minute, and the run's log
   is copied in beside the reports. `members` is the room the report starts with, and it
   grows as members join. */
Report *report_session(Report *report, const wchar_t *song, const wchar_t *base, int stems,
                       int members, int rate);

/* The page of a member, created on first use and named for the member rather than the
   stem it plays: the instance's own take, or the class/sound a copy plays, so every
   take of one device is the one member and its takes are one recording. A copy is
   known by its own key, so a member that leaves never hands its page to the one after
   it, and a member whose stems have all left keeps its page and its recording. An
   instrument instance reports only the take it plays, so its copies have none. */
int report_own(Report *report);
int report_copy(Report *report, int key, const wchar_t *sound, const wchar_t *file);

/* Mono samples of a member's audio as it played, at its own rate: a member with no
   stems left is handed silence, so its recording covers the whole session. */
void report_take(Report *report, int member, const float *samples, int frames, int rate);

/* One member's reading at this tick: its curves, its segment, its rating and the
   histogram it carries. */
void report_tick(Report *report, int member, const SsReading *reading);

/* A pattern the app cut on the member, in session milliseconds: `frame` is the reading
   its finish was seen on, which carries the span onto the take's own timeline. */
void report_pattern(Report *report, int member, double from, double to, long long frame);

/* The span the member's pattern covers so far, taken from the pattern the app is
   cutting, so a page written before the cut finishes still shows it. */
void report_pattern_live(Report *report, int member, double from, double to, long long frame);

/* Writes the reports, closes the takes and frees the report. */
int report_finish(Report *report);

#endif
