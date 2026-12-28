/* The one grid the app rates and cuts on, shared by the live session and a replay. */

#ifndef RESTLESS_RATING_GRID_H
#define RESTLESS_RATING_GRID_H

#include "report.h"

#define RATING_BANDS 4
/* The analyzer reads 0.2 s past a frame before it settles a peak, the same delay the
   exporter gives it, so the live report finds the same peaks as the exported videos. */
#define RATING_ANALYZER_DELAY 200
#define PATTERN_SEGMENT_DRIFT 49.0  /* ms: the drift that is still the same segment */

typedef struct {
    double from, to;             /* session ms */
    double segment;              /* the length it was cut on, ms */
    double patternRating;        /* smallest segment rating times segment count */
    int segments;                /* whole segments the pattern holds */
} PatternSpan;

typedef struct {
    int active;                  /* a pattern is being cut */
    PatternSpan span;            /* its span so far */
    PatternSpan done;            /* the last one finished */
    int hasDone;
    int fresh;                   /* finished since the report last took it */
    double min, value;           /* its weakest segment rating, and its pattern rating */
    double origin;               /* the loop point its grid is based on, session ms */
    double last;                 /* the last line reported since that origin, or the origin */
    double grid;                 /* the length the grid walks in, ms; 0 until read */
    double line;                 /* the next line, session ms */
    double loop;                 /* the last loop point seen, session ms */
    double switchAt, switchStep; /* the next bar line of a changed segment, and its length */
    double rating;               /* the mean peak score of the last segment rated */
    double clock;                /* the analyzer time of the current reading, ms */
} Pattern;

/* One peak's end and score, on the member's grid clock, which is the timeline the spans
   the app cuts and contests are on. */
typedef struct {
    double at, score;
} RatingPeak;

/* A member's reading for the grid: the segment its lag curve histogram reads, and the
   point of the clock it was read at. */
typedef struct {
    double segment, at;
} RatingReading;

int pattern_start(Pattern *p, double line, double step, double rating);
void pattern_finish(Pattern *p);
void pattern_tick(Pattern *p, const RatingReading *reading, const RatingPeak *marks,
                  int markCount, Report *report, int member, int looped, double loopAt);

#endif
