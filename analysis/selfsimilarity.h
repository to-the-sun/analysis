/* The live self-similarity as a score.
 *
 * One member is one stream of audio: the instance's own, or a stem it plays. The
 * module keeps each member's twelve seconds of 48-frame contexts and reads three
 * things from them every tick: the member's own lag curve (`score`), the `rating`
 * that follows from its `segment`, and its `correlation` against the other members.
 * It also cuts the member's `rating` into patterns, which is what the app records.
 *
 * A cell is the cosine of the frame's 48-frame context against the context one lag
 * earlier; a lag slot is the mean over the 48 newest rows, so a slot is 501 ms of
 * anchor history on a lag's own diagonal.
 */

#ifndef SELF_SIMILARITY_H
#define SELF_SIMILARITY_H

#include <stdbool.h>

#define SS_FRAMES 1150                      /* one frame per 10.43 ms, 12 s of history */
#define SS_SPAN 48                          /* frames in a context: 501 ms */
#define SS_LO 48                            /* first lag read: 501 ms, no overlap */
#define SS_HI (SS_FRAMES - 1 - SS_SPAN)     /* last lag with a full 48 rows behind it */
#define SS_LAGS (SS_HI - SS_LO + 1)
#define SS_FRAME_MS (12000.0 / (double)SS_FRAMES)
#define SS_DONE 8                           /* finished patterns kept per member */

typedef struct {
    const float *score;                     /* SS_LAGS slots from SS_LO */
    const float *correlation;
    int lags;
    double peak_lag;                        /* 0 when no lag is above 0 */
    double segment, rating;
} SsReading;

typedef struct {
    double from, to;                        /* session ms */
    double segment;                         /* the segment length it was cut on, ms */
} SsPattern;

typedef struct SelfSimilarity SelfSimilarity;

/* Room for `capacity` streams: every stem the folder holds needs one. */
SelfSimilarity *ss_create(int capacity);
void ss_destroy(SelfSimilarity *self);

/* Adds a member and returns it, or -1. A freed member's slot is reused. */
int ss_add(SelfSimilarity *self);
void ss_free(SelfSimilarity *self, int member);

/* Mono samples at the member's own rate, as they play. */
void ss_push(SelfSimilarity *self, int member, const float *samples, int frames, int rate);

/* Reads every member once: the newest score row, the peak lag, the histogram, the
   segment, the rating and any pattern the rating has just finished. */
void ss_tick(SelfSimilarity *self);

bool ss_read(SelfSimilarity *self, int member, SsReading *out);
bool ss_pattern(SelfSimilarity *self, int member, SsPattern *out);   /* recording now */
bool ss_span(SelfSimilarity *self, int member, SsPattern *out);     /* now, or the last one */
bool ss_next_pattern(SelfSimilarity *self, int member, SsPattern *out); /* just finished */

/* Each side's correlation averaged over a union of spans, every disputed take's
   windows that end inside it masked out of the reference. `theirs` is the highest of
   the colliding members'. */
void ss_contest(SelfSimilarity *self, int member, double from, double to,
                const int *others, int count, double *own, double *theirs);

#endif
