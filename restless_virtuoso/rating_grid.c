/* See rating_grid.h. The grid, the ratings read from the peak marks, and the cuts. */

#include "rating_grid.h"

#include <math.h>

/* The first line of a grid after a point: whole steps up from the pass's loop point. */
static double grid_line(double origin, double step, double after)
{
    return origin + (floor((after - origin) / step + 1e-9) + 1.0) * step;
}

static double bar_line_at(double origin, double step, double after)
{
    return origin + ceil((after - origin) / step - 1e-9) * step;
}

/* A pattern begins on a line and covers its first whole step. It does not start
   when that span would reach into the last finished pattern. */
int pattern_start(Pattern *p, double line, double step, double rating)
{
    if (p->active || line < p->done.to - 1e-6) return 0;
    p->active = 1;
    p->span.from = line;
    p->span.to = line + step;
    p->span.segment = step;
    p->span.patternRating = rating;
    p->span.segments = 1;
    p->min = p->value = rating;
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

static int loop_reset_due(const Pattern *p)
{
    return !p->active && p->last > p->origin && p->loop > p->origin &&
           p->line > p->loop;
}

static void loop_reset(Pattern *p, double segment)
{
    if (segment > 0.0) p->grid = segment;
    p->last = p->last > p->loop ? p->last : p->loop;
    p->origin = p->loop;
    p->line = grid_line(p->origin, p->grid, p->last);
    p->switchAt = 0.0;
    p->switchStep = 0.0;
}

/* The one grid the app rates and cuts on: lines walked up from the pass's loop point in
   steps of the segment. A segment's rating is the mean score of the peaks in the length
   before its far line, read when that line is reached and the analyzer has settled the
   peaks up to it. The length is the step in play; a drift of the threshold or less
   moves the step, an active pattern's rating window and its reported length with it.
   While no pattern is active the line is kept only when it still lies on the origin
   grid with that step; otherwise the next line is drawn from the origin. A pattern
   covers whole steps, which is why its shade begins and ends on the report's own lines.
   The loop point is the grid's zero line, so a pattern can start on it. A take keeps
   the loop point it started on, so a loop point cannot cut it short. A
   larger change finishes an active pattern on its last old-grid line, then stops grid
   lines and waits for the first bar line of the new step counted from the loop point,
   then switches there, so the next pattern starts on the new grid with a gap. Every
   member, instrument or stem, cuts its own patterns on this grid. */
void pattern_tick(Pattern *p, const RatingReading *reading, const RatingPeak *marks,
                  int markCount, Report *report, int member, int looped, double loopAt)
{
    double now = reading->at;
    double due = now - RATING_ANALYZER_DELAY;
    double segment = reading->segment;

    p->clock = now;
    if (looped) {
        p->loop = loopAt;
        report_loop(report, member, p->loop, reading->at);
    }

    if (!p->active && p->grid <= 0.0) {
        if (segment <= 0.0) return;
        p->grid = segment;
        p->origin = p->loop;
        p->last = p->origin;
        p->line = grid_line(p->origin, p->grid, now);
        p->switchAt = 0.0;
        p->switchStep = 0.0;
    }

    if (loop_reset_due(p)) loop_reset(p, segment);

    int drifting = segment > 0.0 && fabs(segment - p->grid) > PATTERN_SEGMENT_DRIFT;
    int changed = drifting && !p->active;

    if (p->active && !drifting && segment > 0.0) {
        p->span.segment = segment;
        p->grid = segment;
    }

    if (!changed) {
        p->switchAt = 0.0;
        p->switchStep = 0.0;
        if (!p->active && segment > 0.0) {
            p->grid = segment;
            p->line = grid_line(p->origin, p->grid, p->last);
        }
    } else if (p->switchAt <= 0.0 || due < p->switchAt ||
               (due >= p->switchAt && fabs(segment - p->switchStep) > PATTERN_SEGMENT_DRIFT)) {
        p->switchAt = bar_line_at(p->loop > p->origin ? p->loop : p->origin, segment, due);
        p->switchStep = segment;
    }

    for (;;) {
        if (p->switchAt > 0.0 && due >= p->switchAt) {
            double line = p->switchAt;
            double step = p->switchStep > 0.0 ? p->switchStep : p->grid;
            double rating = marks_rating(marks, markCount, line - step, line);

            p->rating = rating;
            report_line(report, member, line, step, rating, reading->at);
            p->last = line;
            p->switchAt = 0.0;
            p->switchStep = 0.0;
            p->grid = step;
            p->line = line + step;
            continue;
        }
        if (p->switchAt > 0.0 || due < p->line) break;

        double line = p->line;
        double step = (p->active && drifting) ? p->grid
                    : (segment > 0.0 ? segment : p->grid);
        double length = p->active ? p->span.segment : step;
        double rating = marks_rating(marks, markCount, line - length, line);

        int closing = p->active && drifting;
        p->rating = rating;
        if (p->active) {
            double candidate = fmin(p->min, rating) * (double)(p->span.segments + 1);

            if (rating > 0.0 && rating <= p->min * (double)(p->span.segments + 1) &&
                candidate > p->value) {
                p->min = fmin(p->min, rating);
                p->value = candidate;
                p->span.patternRating = candidate;
                p->span.segments++;
                p->span.to = line;
            } else {
                pattern_finish(p);
                if (!closing && loop_reset_due(p)) {
                    loop_reset(p, segment);
                    continue;
                }
            }
        }
        double reportStep = p->active ? length : step;
        int keep = 1;
        if (closing) {
            keep = p->active;
            if (p->active) pattern_finish(p);
            p->switchAt = grid_line(p->loop > p->origin ? p->loop : p->origin, segment, line);
            p->switchStep = segment;
            p->grid = step;
            p->line = line + step;
        } else if (!p->active) {
            if (segment > 0.0) p->grid = segment;
            else p->grid = step;
            double next = grid_line(p->origin, p->grid, line);
            keep = fabs(next - p->grid - line) < 1e-6;
            p->switchAt = 0.0;
            p->switchStep = 0.0;
            if (keep && rating > 0.0 && pattern_start(p, line - length, length, rating))
                p->line = line + p->grid;
            else
                p->line = next;
        } else {
            p->grid = step;
            p->line = line + step;
        }

        if (keep) {
            report_line(report, member, line, reportStep, rating, reading->at);
            p->last = line;
        }
    }

    /* A loop point after the grid's origin becomes its base when the grid has
       walked a line from that origin and no pattern is active. Its next line is the
       first step up from the loop point after the last reported line, dropping
       old-grid lines after it. A line with no pattern active is kept only while it is
       still on the origin grid with the current step; otherwise the grid moves on and
       the next line is drawn on the updated grid. A pass shorter than the segment keeps
       its pending line until it settles, so the grid still yields lines. The line
       reads back a whole length from the marks, so moving the grid does not reset a
       rating. */
    if (loop_reset_due(p)) loop_reset(p, segment);
}
