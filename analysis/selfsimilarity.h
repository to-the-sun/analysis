/* The live self-similarity the app rates a member by.
 *
 * One member is one stream of audio: the instance's own, or a stem it plays. The
 * module keeps each member's twelve seconds of 48-frame contexts and their cells,
 * and reads five things from them every tick: the member's own lag curve
 * (`curve`), that curve over the newest 501 ms (`recent`), the `score` of the newest
 * frame, the `rating` that follows from its `segment`, and its `correlation` against
 * the other members. The app cuts the member's `rating` into patterns from
 * these readings.
 *
 * The group's stems are also summed into one song stream, read the same way but
 * with no correlation: its lag curve, peak lag, histogram and segment are the
 * group song's, and a stems group uses that one segment for every member's grid.
 *
 * One cell is the cosine of the frame's 48-frame context against the context one lag
 * earlier. A frame's `score` is the mean of the cosines of its onset, the newest 2 frames
 * of its 8-frame context each against the mean of the older 6, against the ones at the
 * segment and every multiple of that segment in the twelve seconds, so a frame that
 * repeats at one lag also repeats at its multiples. A lag curve slot is the mean of every row on that lag's diagonal in the
 * twelve seconds, and a `recent` slot the mean of the newest 48.
 */

#ifndef SELF_SIMILARITY_H
#define SELF_SIMILARITY_H

#include <stdbool.h>

#define SS_FRAMES 1150                      /* one frame per 10.43 ms, 12 s of history */
#define SS_SPAN 48                          /* frames in a context: 501 ms */
#define SS_SHORT 8                          /* frames in a score's context: 83 ms */
#define SS_ONSET 2                          /* its newest frames, the score's own: 21 ms */
#define SS_LO 48                            /* first lag read: 501 ms, no overlap */
#define SS_HI (SS_FRAMES - 1 - SS_SPAN)     /* last lag with a full 48 rows behind it */
#define SS_LAGS (SS_HI - SS_LO + 1)
#define SS_FRAME_MS (12000.0 / (double)SS_FRAMES)

typedef struct {
    const float *curve;                     /* SS_LAGS slots from SS_LO */
    const float *recent;                    /* the same slots over the newest 501 ms */
    const float *correlation;
    const int *histogram;                   /* SS_LAGS counts of the peak lag, from SS_LO */
    int lags;
    long long frame;                        /* the member's newest frame */
    double peak_lag;                        /* 0 when no lag is above 0 */
    double segment, rating;                 /* the rating is the segment's, held */
    float score;                            /* the newest frame's score */
} SsReading;

typedef struct SelfSimilarity SelfSimilarity;

/* Room for `capacity` streams: every stem the folder holds needs one. */
SelfSimilarity *ss_create(int capacity);
void ss_destroy(SelfSimilarity *self);

/* Adds a member and returns it, or -1. A freed member's slot is reused. */
int ss_add(SelfSimilarity *self);
void ss_free(SelfSimilarity *self, int member);

/* Mono samples at the member's own rate, as they play. */
void ss_push(SelfSimilarity *self, int member, const float *samples, int frames, int rate);

/* Mono samples of the group's stems summed, as they play. They form the song rather
   than a member, so no member's own reading or correlation changes. */
void ss_song_push(SelfSimilarity *self, const float *samples, int frames, int rate);

/* Reads every member and the song once: the lag curves, the peak lag, the histogram,
   the segment, the rating and the frame they end on. */
void ss_tick(SelfSimilarity *self);

bool ss_read(SelfSimilarity *self, int member, SsReading *out);
bool ss_song_read(SelfSimilarity *self, SsReading *out);

/* Drops the song stream, so the next one starts from silence with a new group. */
void ss_song_reset(SelfSimilarity *self);

/* Each side's correlation averaged over a union of spans, every disputed take's
   windows that end inside it masked out of the reference. `theirs` is the highest of
   the colliding members'. */
void ss_contest(SelfSimilarity *self, int member, double from, double to,
                const int *others, int count, double *own, double *theirs);

#endif
