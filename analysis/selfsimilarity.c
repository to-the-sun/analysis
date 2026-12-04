#include "selfsimilarity.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SEGMENT_BINS 10              /* the segment window: ten frames, 104 ms */
#define HIST_SAMPLES 120             /* one sample a tick: twelve seconds */
#define CONTEST_STRIDE 20            /* the union is read every 20 frames, 209 ms */
#define CONTEST_STEP 2               /* and every second lag slot */

typedef struct {
    bool used;
    int need;                        /* samples per frame at the member's rate */
    float *amp;                      /* SS_FRAMES */
    float *ctx;                      /* SS_FRAMES * SS_SPAN, mean removed, unit length */
    float *self;                     /* SS_SPAN rows * SS_FRAMES lags */
    float *cross;                    /* the same rows against the group */
    double *score;                   /* sum over the 48 newest rows, per lag */
    double *corr;
    float *peakScore;                /* score at the peak lag, one per frame */
    int *hist;                       /* samples of the peak lag, one per lag */
    unsigned short histAge[HIST_SAMPLES]; /* the lag each kept sample held, oldest first */
    int histHead, histFill;
    long long start, frames;         /* absolute frame of the first, and how many since */
    long long crossed;               /* absolute frame the cross rows have reached */
    float framePeak;
    int frameFill;
    int peakBin;
    float *outScore, *outCorr;       /* SS_LAGS each, filled by read_member */
    double peakLag, segment, rating;
    int recording;
    long long pStart, pNext;
    int pSegments;
    double pMin, pValue, pSegment;
    long long nextStep;              /* the frame the next rating is read at */
    SsPattern done[SS_DONE];
    int doneHead, doneCount;
} SsMember;

struct SelfSimilarity {
    SsMember *members;
    int capacity;
    float *gsum;                     /* SS_FRAMES * SS_SPAN */
    float *gnorm2;                   /* SS_FRAMES */
    float *dotg;                     /* capacity * SS_FRAMES: ctx_i(f) . gsum(f) */
    long long built, clock;
};

static float dot(const float *a, const float *b)
{
    float sum = 0.0f;

    for (int i = 0; i < SS_SPAN; i++) sum += a[i] * b[i];
    return sum;
}

SelfSimilarity *ss_create(int capacity)
{
    SelfSimilarity *self;

    if (capacity < 1) return NULL;
    if (!(self = calloc(1, sizeof *self))) return NULL;
    if (!(self->members = calloc((size_t)capacity, sizeof *self->members))) {
        free(self);
        return NULL;
    }
    self->capacity = capacity;
    self->gsum = malloc((size_t)SS_FRAMES * SS_SPAN * sizeof *self->gsum);
    self->gnorm2 = calloc(SS_FRAMES, sizeof *self->gnorm2);
    self->dotg = calloc((size_t)capacity * SS_FRAMES, sizeof *self->dotg);
    if (!self->gsum || !self->gnorm2 || !self->dotg) {
        ss_destroy(self);
        return NULL;
    }
    return self;
}

static void free_member(SsMember *m)
{
    free(m->amp);
    free(m->ctx);
    free(m->self);
    free(m->cross);
    free(m->score);
    free(m->corr);
    free(m->peakScore);
    free(m->hist);
    free(m->outScore);
    free(m->outCorr);
    memset(m, 0, sizeof *m);
}

void ss_destroy(SelfSimilarity *self)
{
    if (!self) return;
    for (int i = 0; i < self->capacity; i++) free_member(&self->members[i]);
    free(self->members);
    free(self->gsum);
    free(self->gnorm2);
    free(self->dotg);
    free(self);
}

/* A change of membership invalidates the group sums and every member's newest cross
   rows, so they are read again against the group as it now stands. */
static void group_changed(SelfSimilarity *self)
{
    long long floor = self->clock - SS_FRAMES;
    long long rows = self->clock - SS_SPAN;

    if (floor < 0) floor = 0;
    if (self->built > floor) self->built = floor;
    for (int i = 0; i < self->capacity; i++) {
        SsMember *m = &self->members[i];

        if (!m->used) continue;
        if (m->frames < SS_SPAN) {
            memset(m->corr, 0, SS_FRAMES * sizeof *m->corr);
            memset(m->cross, 0, (size_t)SS_SPAN * SS_FRAMES * sizeof *m->cross);
            m->crossed = m->start;
        } else if (m->crossed > rows) {
            m->crossed = rows;
        }
    }
}

void ss_free(SelfSimilarity *self, int member)
{
    if (!self || member < 0 || member >= self->capacity || !self->members[member].used) return;
    free_member(&self->members[member]);
    group_changed(self);
}

int ss_add(SelfSimilarity *self)
{
    if (!self) return -1;

    for (int i = 0; i < self->capacity; i++) {
        SsMember *m = &self->members[i];

        if (m->used) continue;
        memset(m, 0, sizeof *m);
        m->amp = calloc(SS_FRAMES, sizeof *m->amp);
        m->ctx = calloc((size_t)SS_FRAMES * SS_SPAN, sizeof *m->ctx);
        m->self = calloc((size_t)SS_SPAN * SS_FRAMES, sizeof *m->self);
        m->cross = calloc((size_t)SS_SPAN * SS_FRAMES, sizeof *m->cross);
        m->score = calloc(SS_FRAMES, sizeof *m->score);
        m->corr = calloc(SS_FRAMES, sizeof *m->corr);
        m->peakScore = calloc(SS_FRAMES, sizeof *m->peakScore);
        m->hist = calloc(SS_FRAMES, sizeof *m->hist);
        m->outScore = calloc(SS_LAGS, sizeof *m->outScore);
        m->outCorr = calloc(SS_LAGS, sizeof *m->outCorr);
        if (!m->amp || !m->ctx || !m->self || !m->cross || !m->score || !m->corr ||
            !m->peakScore || !m->hist || !m->outScore || !m->outCorr) {
            free_member(m);
            return -1;
        }
        memset(self->dotg + (size_t)i * SS_FRAMES, 0, SS_FRAMES * sizeof *self->dotg);
        m->used = true;
        m->start = self->clock;
        m->crossed = self->clock;
        m->peakBin = SS_LO;
        group_changed(self);
        return i;
    }
    return -1;
}

/* One frame's context: the last 48 amplitudes ending at the frame, mean removed and
   made unit length. A frame before the member started is silent. */
static void build_context(SsMember *m, long long frame)
{
    long long first = m->start;
    float *v = m->ctx + (size_t)(frame % SS_FRAMES) * SS_SPAN;
    float mean = 0.0f, norm = 0.0f;

    for (int i = 0; i < SS_SPAN; i++) {
        long long at = frame - SS_SPAN + 1 + i;
        v[i] = at < first ? 0.0f : m->amp[at % SS_FRAMES];
        mean += v[i];
    }
    mean /= SS_SPAN;
    for (int i = 0; i < SS_SPAN; i++) {
        v[i] -= mean;
        norm += v[i] * v[i];
    }
    norm = sqrtf(norm);
    if (norm < 1e-6f) {
        memset(v, 0, SS_SPAN * sizeof *v);
        return;
    }
    for (int i = 0; i < SS_SPAN; i++) v[i] /= norm;
}

/* A new frame's own row and its place in the 48-row sums. */
static void push_frame(SsMember *m, float peak)
{
    long long frame = m->start + m->frames;
    int slot = (int)(frame % SS_FRAMES);
    int row = (int)(frame % SS_SPAN);
    const float *v = m->ctx + (size_t)slot * SS_SPAN;
    int top = frame < SS_HI ? (int)frame : SS_HI;

    m->amp[slot] = log1pf(peak);
    build_context(m, frame);

    if (m->frames >= SS_SPAN)
        for (int k = SS_LO; k <= SS_HI; k++) m->score[k] -= m->self[(size_t)row * SS_FRAMES + k];

    for (int k = 1; k <= top; k++) {
        long long at = frame - k;
        float value = at < 0 ? 0.0f : dot(v, m->ctx + (size_t)(at % SS_FRAMES) * SS_SPAN);

        m->self[(size_t)row * SS_FRAMES + k] = value;
    }
    if (top + 1 < SS_FRAMES)
        memset(m->self + (size_t)row * SS_FRAMES + top + 1, 0,
               (size_t)(SS_FRAMES - top - 1) * sizeof *m->self);

    for (int k = SS_LO; k <= SS_HI; k++) m->score[k] += m->self[(size_t)row * SS_FRAMES + k];

    int rows = m->frames + 1 < SS_SPAN ? (int)m->frames + 1 : SS_SPAN;
    m->peakScore[slot] = (float)(m->score[m->peakBin] / rows);
    m->frames++;
}

void ss_push(SelfSimilarity *self, int member, const float *samples, int frames, int rate)
{
    SsMember *m;

    if (!self || member < 0 || member >= self->capacity) return;
    m = &self->members[member];
    if (!m->used || !samples || frames <= 0 || rate <= 0) return;

    if (!m->need) m->need = (int)lround(rate * SS_FRAME_MS / 1000.0);
    if (m->need < 1) m->need = 1;

    for (int i = 0; i < frames; i++) {
        float value = fabsf(samples[i]);

        if (value > m->framePeak) m->framePeak = value;
        if (++m->frameFill < m->need) continue;
        push_frame(m, m->framePeak);
        m->framePeak = 0.0f;
        m->frameFill = 0;
    }
}

/* The group's summed window at one absolute frame, and every member's own dot with it,
   which the correlation needs to take that member back out of the reference. */
static void build_group(SelfSimilarity *self, long long frame)
{
    int slot = (int)(frame % SS_FRAMES);
    float *g = self->gsum + (size_t)slot * SS_SPAN;
    float n2 = 0.0f;

    memset(g, 0, SS_SPAN * sizeof *g);
    for (int i = 0; i < self->capacity; i++) {
        SsMember *m = &self->members[i];

        if (!m->used || frame < m->start || frame >= m->start + m->frames) continue;
        const float *v = m->ctx + (size_t)(frame % SS_FRAMES) * SS_SPAN;

        for (int j = 0; j < SS_SPAN; j++) g[j] += v[j];
    }
    for (int j = 0; j < SS_SPAN; j++) n2 += g[j] * g[j];
    self->gnorm2[slot] = n2;

    for (int i = 0; i < self->capacity; i++) {
        SsMember *m = &self->members[i];

        if (!m->used) continue;
        self->dotg[(size_t)i * SS_FRAMES + slot] =
            frame < m->start || frame >= m->start + m->frames
                ? 0.0f
                : dot(m->ctx + (size_t)(frame % SS_FRAMES) * SS_SPAN, g);
    }
}

/* One frame's cross row: the member's context against the group's, with the member's
   own window taken out of the reference and the result made a cosine. */
static void push_cross(SelfSimilarity *self, int index, long long frame)
{
    SsMember *m = &self->members[index];
    int row = (int)(frame % SS_SPAN);
    int slot = (int)(frame % SS_FRAMES);
    const float *v = m->ctx + (size_t)slot * SS_SPAN;
    int top = frame < SS_HI ? (int)frame : SS_HI;

    if (m->frames >= SS_SPAN)
        for (int k = SS_LO; k <= SS_HI; k++) m->corr[k] -= m->cross[(size_t)row * SS_FRAMES + k];

    for (int k = 1; k <= top; k++) {
        long long at = frame - k;
        float value = 0.0f;

        if (at >= m->start) {
            int ref = (int)(at % SS_FRAMES);
            const float *g = self->gsum + (size_t)ref * SS_SPAN;
            float den = self->gnorm2[ref] + 1.0f -
                        2.0f * self->dotg[(size_t)index * SS_FRAMES + ref];

            if (den > 1e-4f) {
                value = (dot(v, g) - m->self[(size_t)row * SS_FRAMES + k]) / sqrtf(den);
                if (value > 1.0f) value = 1.0f;
                if (value < -1.0f) value = -1.0f;
            }
        }
        m->cross[(size_t)row * SS_FRAMES + k] = value;
    }
    if (top + 1 < SS_FRAMES)
        memset(m->cross + (size_t)row * SS_FRAMES + top + 1, 0,
               (size_t)(SS_FRAMES - top - 1) * sizeof *m->cross);

    for (int k = SS_LO; k <= SS_HI; k++) m->corr[k] += m->cross[(size_t)row * SS_FRAMES + k];
}

static void finish_pattern(SsMember *m, long long frame)
{
    if (!m->recording) return;
    m->recording = 0;

    SsPattern *slot = &m->done[(m->doneHead + m->doneCount) % SS_DONE];
    slot->from = (double)m->pStart * SS_FRAME_MS;
    slot->to = (double)frame * SS_FRAME_MS;
    /* The pattern's own segment, which a segment change has already replaced. */
    slot->segment = m->pSegment;
    if (m->doneCount == SS_DONE) m->doneHead = (m->doneHead + 1) % SS_DONE;
    else m->doneCount++;
}

static void start_pattern(SsMember *m, long long frame, double rating)
{
    m->recording = 1;
    m->pStart = frame;
    m->pSegments = 1;
    m->pMin = m->pValue = rating;
    m->pSegment = m->segment;
}

/* A segment boundary: the rating joins while it raises the pattern, and a segment that
   is worth more on its own ends the pattern and starts the next one. */
static void pattern_step(SsMember *m, long long frame)
{
    double r = m->rating;

    if (!m->recording) {
        if (r > 0.0 && m->segment > 0.0) start_pattern(m, frame, r);
        return;
    }

    if (fabs(m->segment - m->pSegment) > SS_FRAME_MS) {
        finish_pattern(m, frame);
        if (r > 0.0 && m->segment > 0.0) start_pattern(m, frame, r);
        return;
    }

    double candidate = fmin(m->pMin, r) * (double)(m->pSegments + 1);

    if (r > 0.0 && r <= m->pMin * (double)(m->pSegments + 1) &&
        candidate > m->pValue) {
        m->pMin = fmin(m->pMin, r);
        m->pValue = candidate;
        m->pSegments++;
        return;
    }

    finish_pattern(m, frame);
    if (r > 0.0 && m->segment > 0.0) start_pattern(m, frame, r);
}

/* The densest run of ten lag bins, taken as the centre of mass of the samples in it. */
static double pick_segment(const SsMember *m)
{
    long long mass = 0, best = -1;
    int start = SS_LO;

    for (int k = SS_LO; k <= SS_HI; k++) {
        mass += m->hist[k];
        if (k >= SS_LO + SEGMENT_BINS) mass -= m->hist[k - SEGMENT_BINS];
        if (k >= SS_LO + SEGMENT_BINS - 1 && mass > best) {
            best = mass;
            start = k - SEGMENT_BINS + 1;
        }
    }
    if (best <= 0) return 0.0;

    double weight = 0.0, at = 0.0;
    for (int k = start; k < start + SEGMENT_BINS; k++) {
        weight += (double)m->hist[k];
        at += (double)m->hist[k] * (double)k;
    }
    return weight > 0.0 ? at / weight * SS_FRAME_MS : 0.0;
}

static void read_member(SsMember *m)
{
    long long frame = m->start + m->frames - 1;
    int rows = m->frames < SS_SPAN ? (int)m->frames : SS_SPAN;
    int best = SS_LO;
    double top = -2.0;

    if (m->frames <= 0) return;

    for (int k = SS_LO; k <= SS_HI; k++) {
        double value = m->score[k] / rows;

        m->outScore[k - SS_LO] = (float)value;
        m->outCorr[k - SS_LO] = (float)(m->corr[k] / rows);
        if (value > top) {
            top = value;
            best = k;
        }
    }
    m->peakBin = best;
    m->peakLag = top > 0.0 ? (double)best * SS_FRAME_MS : 0.0;

    /* One sample of the peak lag a tick, kept for twelve seconds: the histogram
       follows the tempo instead of the whole take. */
    if (m->histFill == HIST_SAMPLES) {
        m->hist[m->histAge[m->histHead]]--;
        m->histHead = (m->histHead + 1) % HIST_SAMPLES;
        m->histFill--;
    }
    m->histAge[(m->histHead + m->histFill) % HIST_SAMPLES] = (unsigned short)best;
    m->hist[best]++;
    m->histFill++;
    /* A segment is only a reading once the histogram holds two of its own windows;
       before that the densest window is still settling. */
    m->segment = m->histFill >= 2 * SEGMENT_BINS ? pick_segment(m) : 0.0;

    int span = (int)lround(m->segment / SS_FRAME_MS);
    if (span < 1) span = 1;
    if (span > SS_FRAMES) span = SS_FRAMES;
    double sum = 0.0;
    int count = 0;
    for (int i = 0; i < span; i++) {
        long long at = frame - i;

        if (at < m->start) break;
        sum += m->peakScore[(int)(at % SS_FRAMES)];
        count++;
    }
    m->rating = count ? sum / count : 0.0;

    /* The pattern hears one rating per segment, not one per frame. */
    if (frame >= m->nextStep) {
        int step = (int)lround(m->segment / SS_FRAME_MS);

        pattern_step(m, frame);
        if (step < SEGMENT_BINS) step = SEGMENT_BINS;
        m->nextStep = frame + step;
    }
}

void ss_tick(SelfSimilarity *self)
{
    if (!self) return;

    long long clock = self->clock;
    for (int i = 0; i < self->capacity; i++) {
        SsMember *m = &self->members[i];

        if (m->used && m->start + m->frames > clock) clock = m->start + m->frames;
    }
    for (long long f = self->built; f < clock; f++) build_group(self, f);
    self->built = clock;
    self->clock = clock;

    for (int i = 0; i < self->capacity; i++) {
        SsMember *m = &self->members[i];

        if (!m->used) continue;
        while (m->crossed < m->start + m->frames) {
            push_cross(self, i, m->crossed);
            m->crossed++;
        }
        read_member(m);
    }
}

bool ss_read(SelfSimilarity *self, int member, SsReading *out)
{
    SsMember *m;

    if (!self || !out || member < 0 || member >= self->capacity) return false;
    m = &self->members[member];
    if (!m->used || m->frames <= 0) return false;

    out->score = m->outScore;
    out->correlation = m->outCorr;
    out->lags = SS_LAGS;
    out->peak_lag = m->peakLag;
    out->segment = m->segment;
    out->rating = m->rating;
    return true;
}

bool ss_pattern(SelfSimilarity *self, int member, SsPattern *out)
{
    SsMember *m;

    if (!self || !out || member < 0 || member >= self->capacity) return false;
    m = &self->members[member];
    if (!m->used || !m->recording) return false;

    out->from = (double)m->pStart * SS_FRAME_MS;
    out->to = (double)(m->start + m->frames - 1) * SS_FRAME_MS;
    out->segment = m->pSegment;
    return true;
}

bool ss_span(SelfSimilarity *self, int member, SsPattern *out)
{
    SsMember *m;

    if (!self || !out || member < 0 || member >= self->capacity) return false;
    m = &self->members[member];
    if (!m->used) return false;

    if (m->recording) {
        out->from = (double)m->pStart * SS_FRAME_MS;
        out->to = (double)(m->start + m->frames - 1) * SS_FRAME_MS;
        out->segment = m->pSegment;
        return true;
    }
    if (!m->doneCount) return false;
    *out = m->done[(m->doneHead + m->doneCount - 1) % SS_DONE];
    return true;
}

bool ss_next_pattern(SelfSimilarity *self, int member, SsPattern *out)
{
    SsMember *m;

    if (!self || !out || member < 0 || member >= self->capacity) return false;
    m = &self->members[member];
    if (!m->used || !m->doneCount) return false;

    *out = m->done[m->doneHead];
    m->doneHead = (m->doneHead + 1) % SS_DONE;
    m->doneCount--;
    return true;
}

static bool member_has(const SsMember *m, long long frame)
{
    return m->used && frame >= m->start && frame < m->start + m->frames;
}

/* One side's correlation curve with the reference masked, averaged over the union. */
static double contest_side(SelfSimilarity *self, int index, int from, int to,
                           const int *exclude, int count)
{
    SsMember *m = &self->members[index];
    float *mg = malloc((size_t)SS_FRAMES * SS_SPAN * sizeof *mg);
    float *mgn2 = malloc((size_t)SS_FRAMES * sizeof *mgn2);
    float *mdot = malloc((size_t)SS_FRAMES * sizeof *mdot);
    double total = 0.0;
    int samples = 0;

    if (!mg || !mgn2 || !mdot) {
        free(mg);
        free(mgn2);
        free(mdot);
        return 0.0;
    }

    long long end = m->start + m->frames - 1;
    long long oldest = end - SS_FRAMES + 1;
    long long floor = self->clock - SS_FRAMES;

    if (oldest < m->start) oldest = m->start;
    if (oldest < floor) oldest = floor;
    if (from < oldest) from = (int)oldest;
    if (to > end) to = (int)end;
    if (to < from) {
        free(mg);
        free(mgn2);
        free(mdot);
        return 0.0;
    }
    for (long long g = oldest; g <= end; g++) {
        int slot = (int)(g % SS_FRAMES);
        float *ref = mg + (size_t)slot * SS_SPAN;
        float n2 = 0.0f;
        bool inside = g >= from && g <= to;

        memcpy(ref, self->gsum + (size_t)slot * SS_SPAN, SS_SPAN * sizeof *ref);
        if (inside)
            for (int i = 0; i < count; i++) {
                SsMember *other = &self->members[exclude[i]];

                if (!member_has(other, g)) continue;
                const float *v = other->ctx + (size_t)(g % SS_FRAMES) * SS_SPAN;
                for (int j = 0; j < SS_SPAN; j++) ref[j] -= v[j];
            }
        for (int j = 0; j < SS_SPAN; j++) n2 += ref[j] * ref[j];
        mgn2[slot] = n2;
        mdot[slot] = member_has(m, g) ? dot(m->ctx + (size_t)(g % SS_FRAMES) * SS_SPAN, ref) : 0.0f;
    }

    for (int f = from; f <= to; f += CONTEST_STRIDE) {
        double peak = -2.0;

        for (int k = SS_LO; k <= SS_HI; k += CONTEST_STEP) {
            double sum = 0.0;
            int rows = 0;

            for (int r = 0; r < SS_SPAN; r++) {
                long long row = f - r, g = row - k;

                if (row < oldest || g < oldest || !member_has(m, g)) continue;
                int rs = (int)(row % SS_FRAMES), gs = (int)(g % SS_FRAMES);
                const float *ctx_row = m->ctx + (size_t)rs * SS_SPAN;
                double den = (double)mgn2[gs] + 1.0 - 2.0 * mdot[gs];

                if (den <= 1e-4) continue;
                double value = (dot(ctx_row, mg + (size_t)gs * SS_SPAN) -
                                dot(ctx_row, m->ctx + (size_t)gs * SS_SPAN)) / sqrt(den);
                if (value > 1.0) value = 1.0;
                if (value < -1.0) value = -1.0;
                sum += value;
                rows++;
            }
            if (rows && sum / rows > peak) peak = sum / rows;
        }
        if (peak > -2.0) {
            total += peak;
            samples++;
        }
    }

    free(mg);
    free(mgn2);
    free(mdot);
    return samples ? total / samples : 0.0;
}

void ss_contest(SelfSimilarity *self, int member, double from, double to,
                const int *others, int count, double *own, double *theirs)
{
    int a, b;

    if (own) *own = 0.0;
    if (theirs) *theirs = 0.0;
    if (!self || member < 0 || member >= self->capacity || !self->members[member].used) return;

    a = (int)ceil(from / SS_FRAME_MS);
    b = (int)floor(to / SS_FRAME_MS);
    {
        long long start = self->members[member].start;
        long long end = start + self->members[member].frames - 1;
        long long oldest = end - SS_FRAMES + 1;
        long long floor = self->clock - SS_FRAMES;

        if (oldest < start) oldest = start;
        if (oldest < floor) oldest = floor;
        if (a < start) a = (int)start;
        if (b > end) b = (int)end;
        if (a < oldest) a = (int)oldest;
    }
    if (b < a) return;

    if (own) *own = contest_side(self, member, a, b, others, count);
    if (theirs) {
        /* Every take in the dispute is out of both sides' reference, so none of them
           props up another. */
        int *dispute = malloc(2 * ((size_t)count + 1) * sizeof *dispute);
        int *exclude;
        int total = 0;

        /* Without the lists there is no contest to win, so the take loses rather
           than pruning the stems it never faced. */
        if (!dispute) {
            *theirs = 1.0;
            return;
        }
        exclude = dispute + count + 1;
        for (int i = 0; i < count; i++) dispute[total++] = others[i];
        dispute[total++] = member;

        for (int i = 0; i < count; i++) {
            SsMember *other = &self->members[others[i]];
            int n = 0;
            double value;

            if (!other->used) continue;
            for (int j = 0; j < total; j++)
                if (dispute[j] != others[i]) exclude[n++] = dispute[j];
            value = contest_side(self, others[i], a, b, exclude, n);
            if (value > *theirs) *theirs = value;
        }
        free(dispute);
    }
}
