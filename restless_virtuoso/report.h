/* The session's reports, written by the instance itself.
 *
 * A member hands over every peak its analyzer scores, with the qualifiers the peak
 * was scored on and the accumulated buffer it was scored against: the twelve seconds
 * before its own end, one sample each millisecond. The instrument keeps its own take's
 * history apart from the jamming group's, because its segment is read from the solo
 * one. Nothing is recomputed here: a report is the running code's own account of the
 * session rather than a reconstruction of it.
 */

#ifndef RESTLESS_REPORT_H
#define RESTLESS_REPORT_H

#include <wchar.h>

#include "../analysis/cumulative_flux.h"
#include "../analysis/selfsimilarity/selfsimilarity.h"

#define REPORT_MARKS 2048           /* every peak, halved to this many when full */
#define REPORT_LEN 12001            /* one sample each millisecond of the 12 s window */

typedef struct Report Report;

enum { REPORT_SOLO, REPORT_GROUP };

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

/* How many milliseconds of the member's take have been written so far. */
double report_taken(const Report *report, int member);

/* The member's own self-similarity at this tick, kept for the reference panel. */
void report_tick(Report *report, int member, const SsReading *reading);

/* The group song's self-similarity, counted once into the history every stems page
   reads. */
void report_song(Report *report, const SsReading *reading);

/* Everything the member's own analyzer scored in this chunk, and the four bands' flux
   and smoothed flux for the chunk. `at_ms` is where the member's take had reached.
   Each peak keeps its own buffer, so a report shows exactly the samples the score
   and the qualifiers were read from. */
void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk,
                  double end_ms, double at_ms);

/* The lag histogram of one buffer, once a second, with the segment the analyzer read
   from it. */
void report_hist(Report *report, int which, const int *histogram, int len, double segment,
                 double at_ms);

/* A line of the grid the app rates and cuts on, in session milliseconds, and the mean
   peak score of the segment ending there: `at_ms` carries both onto the take's own
   timeline. */
void report_line(Report *report, int member, double at, double step, double rating,
                 double at_ms);

/* The mean peak score of the peaks the member's report holds in one span, which is the
   number its segment boxes show. Both times are on the analyzer's clock and `at_ms`
   carries them onto the take's timeline. */
double report_rating(const Report *report, int member, double from, double to, double at_ms);

/* A pattern the app cut on the member, in session milliseconds: `at_ms` is the reading
   its finish was seen on, which carries the span onto the take's own timeline. */
void report_pattern(Report *report, int member, double from, double to, double at_ms);

/* The transcript's patterns for the stems pages: `members[i]` is the page of the member
   the pattern entered as, `spans[i]` its start and end in song milliseconds on one
   pass, and `pass_ms` the length of one pass of the song. Each page shades them on
   every pass of its take. */
void report_transcript(Report *report, const int *members, const double (*spans)[2],
                       int count, double pass_ms);

/* Writes the reports, closes the takes and frees the report. */
int report_finish(Report *report);

#endif
