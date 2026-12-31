/* See rating_grid.h. The grid, the ratings read from the peak marks, and the cuts. */

#include "rating_grid.h"

#include <math.h>

/* A pattern begins on a line and covers its first whole step. It does not start
   when that span would reach into the last finished pattern. */
int pattern_start(Pattern *p, double line, double step, double rating)
{
    if (p->active || line < p->done.to - 1e-6) return 0;
    p->active = 1;
    p->span.from = line;
    p->span.to = line + step;
    p->span.segment = step;
    p->span.patternRating = rating * step / 1000.0;
    p->span.segments = 1;
    p->min = rating;
    p->value = p->span.patternRating;
    return 1;
}

/* A pattern ends where its last whole step does. */
void pattern_finish(Pattern *p)
{
    if (!p->active) return;
    p->active = 0;
    p->span.patternRating = p->value;
    p->done = p->span;
    p->hasDone = 1;
    p->fresh = 1;
}

/* The mean score of the peaks in one span, which is the rating the report's segment
   boxes show for the same span. */
static double marks_rating(const RatingPeak *marks, int count, double from, double to)
{
    double sum = 0.0;
    int used = 0;

    for (int i = 0; i < count; i++)
        if (marks[i].at >= from && marks[i].at < to) {
            sum += marks[i].score;
            used++;
        }
    return used ? sum / (double)used : 0.0;
}

/* Each member walks its own grid by its solo segment. A line is the end of one step
   and the rating is the mean score of the peaks in that step. A drift of the threshold
   or less moves the next line and an active pattern's length with it. A larger change
   ends an active pattern at its true end and puts the next line one new segment past it,
   discarding the line that decided the end; with no active pattern it moves the next line
   to one step of the new segment past the last line. Loop points are only reported, never
   used as a grid origin. */
void pattern_tick(Pattern *p, const RatingReading *reading, const RatingPeak *marks,
                  int markCount, Report *report, int member, int looped, double loopAt)
{
    double now = reading->at;
    double due = now - RATING_ANALYZER_DELAY;
    double segment = reading->segment;

    p->clock = now;
    if (looped) {
        report_loop(report, member, loopAt, now);
        /* A chosen loop ends an active pattern at the segment line the song resets on,
           and keeps the next one from starting across that line. */
        if (p->active) {
            if (loopAt > p->span.from) p->span.to = loopAt;
            pattern_finish(p);
        }
        if (p->done.to < loopAt) p->done.to = loopAt;
    }

    if (!p->active && p->grid <= 0.0) {
        if (segment <= 0.0) return;
        p->grid = segment;
        p->line = now + segment;
    }

    int drifting = segment > 0.0 && fabs(segment - p->grid) > PATTERN_SEGMENT_DRIFT;

    if (!p->active && drifting) {
        p->line = p->line - p->grid + segment;
        p->grid = segment;
        drifting = 0;
    } else if (p->active && !drifting && segment > 0.0) {
        p->line = p->line - p->grid + segment;
        p->grid = p->span.segment = segment;
    }

    for (;;) {
        if (due < p->line) break;
        if (p->active && drifting) {
            pattern_finish(p);
            p->grid = segment;
            p->line = p->done.to + segment;
            drifting = 0;
            continue;
        }
        double line = p->line, step = p->grid;
        double rating = marks_rating(marks, markCount, line - step, line);

        p->rating = rating;
        if (p->active) {
            double candidate = fmin(p->min, rating) * (line - p->span.from) / 1000.0;

            if (rating > 0.0 && candidate > p->value) {
                p->min = fmin(p->min, rating);
                p->value = candidate;
                p->span.patternRating = candidate;
                p->span.segments++;
                p->span.to = line;
            } else pattern_finish(p);
        }
        if (!p->active) {
            if (segment > 0.0) p->grid = segment;
            if (rating > 0.0) pattern_start(p, line - step, step, rating);
        }
        p->line = line + p->grid;
        report_line(report, member, line, step, rating, now);
    }
}
