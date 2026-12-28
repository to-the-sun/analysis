/* The session's reports, written by the instance itself.
 *
 * A member hands over every peak its analyzer scores, with the qualifiers the peak
 * was scored on and the accumulated buffer it was scored against: the twelve seconds
 * before its own end, one sample each millisecond. Every member is scored against its
 * own accumulated buffer, so every member page shows its own solo history.
 * Nothing is recomputed here: a report is the running code's own account of the
 * session rather than a reconstruction of it.
 */

#ifndef RESTLESS_REPORT_H
#define RESTLESS_REPORT_H

#include <wchar.h>

#include "../analysis/cumulative_flux.h"
#include "../analysis/selfsimilarity/selfsimilarity.h"

#define RATING_WINDOW_MS 12000      /* the analyzer's window, ms */
#define REPORT_LEN (RATING_WINDOW_MS + 1) /* one sample each millisecond of the window */

typedef struct Report Report;

/* Keeps the session's report on the song it is inside, opening it on the first block.
   `song` is the take's own folder and `base` the folder of the song it jams into, and
   nothing while none is playing: the session's folder is made the first time a song is
   known, or beside the program once the session has played none for a minute, with one
   index.html for every report in it and the run's logs beside it. `name` is an
   instrument report's name, its device and input, and is ignored for stems.
   `members` is the room the report starts with, and it grows as members join. */
Report *report_session(Report *report, const wchar_t *song, const wchar_t *base, int stems,
                       int members, int rate, const char *name);

/* Opens a report directly in `folder`, which it makes if needed, for a replay of one
   member's recording: every file sits in that folder, the member is `member`, and the
   page keeps the source report's `title`, `track` and `instance`. `tolerance_ms` is
   the hard qualifier tolerance, zero for the live setting. */
Report *report_replay(const char *folder, const char *instance, const char *member,
                      const char *track, const char *title, int stems, int rate,
                      double start_ms, double tolerance_ms);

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

/* The member's own self-similarity at this tick, for its segment and solo lag curve. */
void report_tick(Report *report, int member, const SsReading *reading);

/* The group song's self-similarity at this tick, for the song segment and the song
   lag curve and histogram every stems page reads, at the shared time `at_ms` the
   group history is kept on. */
void report_song(Report *report, const SsReading *reading, double at_ms);

/* Everything the member's own analyzer scored in this chunk, and the four bands' flux
   and smoothed flux for the chunk. `at_ms` is where the member's take had reached.
   Each peak keeps its own buffer, so a report shows exactly the samples the score
   and the qualifiers were read from. */
void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk,
                  double end_ms, double at_ms);

/* The lag histogram of the member's own accumulated buffer, once a second, with the
   segment the analyzer read from it. */
void report_hist(Report *report, int member, const int *histogram, int len, double segment,
                 double at_ms);

/* A line of the grid the app rates and cuts on, in session milliseconds, and the mean
   peak score of the segment ending there: `at_ms` carries both onto the take's own
   timeline. */
void report_line(Report *report, int member, double at, double step, double rating,
                 double at_ms);

/* A loop point of the pass, or the song's first cue, in session milliseconds, carried
   onto the take's own timeline by the reading it was seen on. */
void report_loop(Report *report, int member, double at, double at_ms);

/* The segment length the grid is waiting to switch to at the session time `until`;
   zero clears the wait. `at_ms` carries it onto the take's own timeline. */
void report_pending(Report *report, int member, double until, double step, double at_ms);

/* A pattern the app cut on the member, in session milliseconds: `at_ms` is the reading
   its finish was seen on, which carries the span onto the take's own timeline. */
void report_pattern(Report *report, int member, double from, double to, double at_ms);

/* Finishes the report files, closes the takes and frees the report. The data
   was written as it was made; this closes the last bytes and moves the files into
   place. */
int report_finish(Report *report);

/* The UTF-8 path of the run's report folder, or an empty string before it is known. */
const char *report_session_folder(const Report *report);

#endif
