/* See report.h. Every qualifier kept here is the one analyzer_process_peak scored:
   `ms` is where it snapped, `orig` is where it sat before snapping and `val` is
   the score it earned. Nothing is recomputed. */

#include "report.h"
#include "report_page.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>

/* A song's [reports] folder sits deep enough that a member's files can pass the 260
   characters a plain open allows, so every path goes through the wide, long-path form
   the rest of the app uses. */
static void wide_path(const char *path, wchar_t *out, size_t size, int prefix)
{
    wchar_t wide[2048];

    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 2047) <= 0) {
        out[0] = 0;
        return;
    }
    if (wide[0] == L'\\' && wide[1] == L'\\' && (wide[2] == L'?' || wide[2] == L'.')) {
        /* The song's own path is already in the long form, which takes no forward
           slashes and must not be prefixed a second time. */
        for (wchar_t *p = wide; *p; p++) if (*p == L'/') *p = L'\\';
        wcsncpy(out, wide, size - 1);
        out[size - 1] = 0;
    } else if (prefix && wide[0] && wide[1] == L':') {
        for (wchar_t *p = wide; *p; p++) if (*p == L'/') *p = L'\\';
        swprintf(out, size, L"\\\\?\\%ls", wide);
    } else if (prefix && wide[0] == L'\\' && wide[1] == L'\\') {
        for (wchar_t *p = wide; *p; p++) if (*p == L'/') *p = L'\\';
        swprintf(out, size, L"\\\\?\\UNC%ls", wide + 1);
    } else {
        wcsncpy(out, wide, size - 1);
        out[size - 1] = 0;
    }
}

static int make_dir(const char *path)
{
    wchar_t wide[2200];

    wide_path(path, wide, 2200, 1);
    return wide[0] ? _wmkdir(wide) : -1;
}

static FILE *open_file(const char *path, const char *mode)
{
    wchar_t wide[2200], wide_mode[8];

    wide_path(path, wide, 2200, 1);
    if (!wide[0] || MultiByteToWideChar(CP_UTF8, 0, mode, -1, wide_mode, 8) <= 0) return NULL;
    return _wfopen(wide, wide_mode);
}
#else
#define make_dir(path) mkdir(path, 0777)
#define open_file(path, mode) fopen(path, mode)
#endif

#define WAV_HEADER 44

/* The average lag buffer, sampled once a second for the lag view. It is the group's, so
   it is taken once; each member reads it at whatever point its own take had reached. */
typedef struct {
    float *lag;
    int len;
} ReportSnapshot;

/* A qualifier as the analyzer scored it, placed on the member's take. */
typedef struct {
    double ms, orig, val;
} ReportQualifier;

/* The group buffer as it stood at one peak, with the score that peak was given and the
   qualifiers it was scored on: the buffer and the marks belong to the same moment, so
   each mark sits on the high point it was snapped to and its colour matches the mean. */
typedef struct {
    double key, at, score;
    float *values;
    ReportQualifier *quals;
    int count, cap, len;
} ReportPeak;

typedef struct {
    char name[256], take[1400];
    wchar_t palette[1400];     /* the take's own file, played as it is */
    ReportMark *marks;
    int mark_count, mark_alloc;
    FILE *wav;
    long wav_frames;
    float *pending;     /* the take's audio until its song names the folder */
    long long pending_count, pending_alloc;
    double take_ms;     /* the take's own length, which is the timeline it is read on */
    double offset_ms;   /* where the take starts on the analyzer's clock */
    int rate, page;
    /* A member's own analyzer scores its own audio, so its peaks are its own: two
       members share nothing but the session's clock. */
    ReportPeak peaks[REPORT_SNAPSHOTS];
    int peak_count, peak_head;
    /* The session's ticks and lag snapshots on the take's own clock, which is the one
       its page draws: a member that started later is further back in the group's. */
    double *bars, *ratings, snap_at[REPORT_SNAPSHOTS];
    int tick_count, tick_alloc;
} ReportMember;

struct Report {
    char folder[1024], kind[32], instance[256];
    wchar_t song[1024], root[1024];
    SYSTEMTIME started;
    ULONGLONG opened;
    int rate;
    double tolerance;
    ReportMember members[REPORT_MEMBERS];
    int member_count, steps;
    ReportSnapshot snapshots[REPORT_SNAPSHOTS];
    int snapshot_count, snapshot_head, score_seen;
    double score_min, score_max;
};

static void report_snapshot(Report *report, const double *lag, int len);

/* The run's log sits in the program's [logs] folder and is still being written while the
   reports are finished, so it is copied into the session's folder with them and again as
   the process exits: closing the console with its own button ends the process without
   running the exit handlers. */
static char copy_log_to[1024];
static int copy_log_armed;

static void narrow_path(const wchar_t *wide, char *out, size_t size)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)size, NULL, NULL)) out[0] = 0;
}

static void copy_bytes(const char *from, const char *to)
{
    char buffer[8192];
    size_t read;
    FILE *source = open_file(from, "rb");

    if (!source) return;
    FILE *target = open_file(to, "wb");
    if (target) {
        while ((read = fread(buffer, 1, sizeof buffer, source)) > 0)
            fwrite(buffer, 1, read, target);
        fclose(target);
    }
    fclose(source);
}

/* The log this process opened is the one created nearest its own start, which keeps a
   second instance's log from being the one copied. */
static void copy_log(void)
{
    wchar_t module[1024], folder[1200], pattern[1400], stem[256], choice[512], *slash, *dot;
    char dir[1200], name[1536], from[2800], to[2900];
    WIN32_FIND_DATAW entry;
    FILETIME created, exited, kernel, user;
    ULARGE_INTEGER start, made;
    unsigned long long gap = ~0ULL;
    HANDLE find;

    if (!copy_log_to[0] || !GetModuleFileNameW(NULL, module, 1023)) return;
    if (!(slash = wcsrchr(module, L'\\')) || slash - module > 900) return;
    wcsncpy(stem, slash + 1, 255);
    stem[255] = 0;
    if ((dot = wcsrchr(stem, L'.'))) *dot = 0;
    slash[1] = 0;
    swprintf(folder, 1200, L"%ls[logs]\\", module);
    swprintf(pattern, 1400, L"%ls%ls-*.log", folder, stem);

    find = FindFirstFileW(pattern, &entry);
    if (find == INVALID_HANDLE_VALUE) return;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    start.LowPart = created.dwLowDateTime;
    start.HighPart = created.dwHighDateTime;
    choice[0] = 0;
    do {
        unsigned long long at;

        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        made.LowPart = entry.ftCreationTime.dwLowDateTime;
        made.HighPart = entry.ftCreationTime.dwHighDateTime;
        at = made.QuadPart > start.QuadPart ? made.QuadPart - start.QuadPart
                                            : start.QuadPart - made.QuadPart;
        if (at >= gap) continue;
        gap = at;
        wcsncpy(choice, entry.cFileName, 511);
        choice[511] = 0;
    } while (FindNextFileW(find, &entry));
    FindClose(find);
    if (!choice[0]) return;

    narrow_path(folder, dir, sizeof dir);
    narrow_path(choice, name, sizeof name);
    snprintf(from, sizeof from, "%s%s", dir, name);
    snprintf(to, sizeof to, "%s/%s", copy_log_to, name);
    copy_bytes(from, to);
}

/* The session's timeline is the recording: it runs across passes, so a mark, a bar
   and a snapshot all sit at the point in the take their audio was written. */
static double report_clock(const Report *report)
{
    double at = 0.0;

    for (int i = 0; i < report->member_count; i++)
        if (report->members[i].take_ms > at) at = report->members[i].take_ms;
    return at;
}

static int make_dirs(const char *path)
{
    char copy[1024];
    size_t length = strlen(path);

    if (length >= sizeof copy) return -1;
    memcpy(copy, path, length + 1);
    for (size_t i = 1; i < length; i++) {
        if (copy[i] != '/' && copy[i] != '\\') continue;
        char held = copy[i];
        copy[i] = 0;
        make_dir(copy);
        copy[i] = held;
    }
    return make_dir(copy);
}

/* A member's name becomes its folder, so anything Windows refuses is folded. */
static void safe_name(char *out, size_t size, const char *name)
{
    size_t used = 0;

    for (const char *p = name; *p && used + 1 < size; p++)
        out[used++] = strchr("<>:\"/\\|?*", *p) ? '-' : *p;
    while (used && (out[used - 1] == ' ' || out[used - 1] == '.')) used--;
    out[used] = 0;
    if (!used) snprintf(out, size, "member");
}

static void write_wav_header(FILE *file, int rate)
{
    unsigned char header[WAV_HEADER] = {0};
    unsigned shorts[4] = {(unsigned)rate, (unsigned)(rate * 2), 0x00100001u, 0};

    memcpy(header, "RIFF", 4);
    memcpy(header + 8, "WAVEfmt ", 8);
    memcpy(header + 16, "\x10\x00\x00\x00\x01\x00\x01\x00", 8);
    memcpy(header + 24, shorts, 4);
    memcpy(header + 28, shorts + 1, 4);
    memcpy(header + 32, shorts + 2, 4);
    memcpy(header + 36, "data", 4);
    fwrite(header, 1, WAV_HEADER, file);
}

static void close_wav(ReportMember *member)
{
    if (!member->wav) return;
    unsigned size = (unsigned)(member->wav_frames * 2 + WAV_HEADER - 8);
    unsigned data = (unsigned)(member->wav_frames * 2);

    fseek(member->wav, 4, SEEK_SET);
    fwrite(&size, 4, 1, member->wav);
    fseek(member->wav, WAV_HEADER - 4, SEEK_SET);
    fwrite(&data, 4, 1, member->wav);
    fclose(member->wav);
    member->wav = NULL;
}

static void write_samples(Report *report, ReportMember *held, const float *samples, int frames,
                          int rate);

#define REPORT_WAIT_MS 60000                /* how long a report waits for its song */

static Report *report_new(const char *kind, const char *instance, int rate, const SYSTEMTIME *started)
{
    Report *report = calloc(1, sizeof *report);

    if (!report) return NULL;
    snprintf(report->kind, sizeof report->kind, "%s", kind ? kind : "instrument");
    snprintf(report->instance, sizeof report->instance, "%s", instance ? instance : "");
    report->rate = rate;
    report->started = *started;
    return report;
}

/* The session's folder, made the first time the song it belongs to is known: `base`
   is that song's [stems] or [palettes] folder, and nothing for the program's own
   folder. Every take held until then is written out as it lands. */
static void use_folder(Report *report, const wchar_t *base)
{
    wchar_t root[1024] = L"", folder[1200], *last;
    char narrow[1300];
    size_t length;

    if (!report || report->folder[0]) return;
    if (base && base[0]) wcsncpy(root, base, 1023);
    else if (GetModuleFileNameW(NULL, root, 1023) && (last = wcsrchr(root, L'\\'))) *last = 0;

    /* A stems instance hands over its song's [stems] folder and a jamming instrument
       the [palettes] one, both with a separator on the end. The reports sit in the
       song's own folder beside either, and the long path carries no repeated or
       empty component on the way there. */
    length = wcslen(root);
    while (length > 3 && (root[length - 1] == L'\\' || root[length - 1] == L'/') &&
           root[length - 2] != L':')
        length--;
    root[length] = 0;
    last = wcsrchr(root, L'\\');
    if (last && (!_wcsicmp(last + 1, L"[stems]") || !_wcsicmp(last + 1, L"[palettes]"))) *last = 0;

    length = wcslen(root);
    swprintf(folder, 1200, L"%ls%ls[reports]\\%04d-%02d-%02d-%02d-%02d-%02d_%ls_%lu",
             root, length && (root[length - 1] == L'\\' || root[length - 1] == L'/') ? L"" : L"\\",
             report->started.wYear, report->started.wMonth, report->started.wDay,
             report->started.wHour, report->started.wMinute, report->started.wSecond,
             !strcmp(report->kind, "stems") ? L"stems" : L"instrument",
             (unsigned long)GetCurrentProcessId());
    narrow_path(folder, narrow, sizeof narrow);
    snprintf(report->folder, sizeof report->folder, "%s", narrow);
    wcsncpy(report->root, root, 1023);
    make_dirs(report->folder);
    snprintf(copy_log_to, sizeof copy_log_to, "%s", report->folder);
    if (!copy_log_armed) atexit(copy_log);
    copy_log_armed = 1;

    for (int i = 0; i < report->member_count; i++) {
        ReportMember *held = &report->members[i];
        float *pending = held->pending;
        long long count = held->pending_count;
        int rate = held->rate;

        if (!count) continue;
        held->pending = NULL;
        held->pending_count = held->pending_alloc = 0;
        for (long long at = 0; at < count;) {
            int step = (int)(count - at < 65536 ? count - at : 65536);

            write_samples(report, held, pending + at, step, rate);
            at += step;
        }
        free(pending);
    }
}

/* The session, named for when it began and its process, so two instances never share
   a report. */
static Report *open_session(int stems, int rate)
{
    SYSTEMTIME now;
    char instance[256];
    Report *report;

    GetLocalTime(&now);
    snprintf(instance, sizeof instance, "%s instance %lu, %04d-%02d-%02d %02d:%02d:%02d",
             stems ? "stems" : "instrument", (unsigned long)GetCurrentProcessId(),
             now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    report = report_new(stems ? "stems" : "instrument", instance, rate, &now);
    if (report) report->opened = GetTickCount64();
    return report;
}

/* The session's report, kept on the song it is inside: `base` is the folder that song's
   own instance handed over and nothing while none is playing. Its own folder is made
   the first time a song is known, so an instance that started on its own still lands
   in that song's [reports], and beside the program once it has played no song for
   REPORT_WAIT_MS. */
Report *report_session(Report *report, const wchar_t *base, int stems, int rate)
{
    if (!report) {
        if (rate <= 0) return NULL;
        report = open_session(stems, rate);
        if (!report) return NULL;
    }
    if (base && base[0]) wcsncpy(report->song, base, 1023);
    if (report->song[0]) use_folder(report, report->song);
    else if (GetTickCount64() - report->opened >= REPORT_WAIT_MS) use_folder(report, NULL);
    return report;
}

static void report_close(Report *report)
{
    if (!report) return;
    for (int i = 0; i < report->member_count; i++) {
        close_wav(&report->members[i]);
        free(report->members[i].pending);
        free(report->members[i].marks);
        free(report->members[i].bars);
        free(report->members[i].ratings);
        for (int p = 0; p < REPORT_SNAPSHOTS; p++) {
            free(report->members[i].peaks[p].values);
            free(report->members[i].peaks[p].quals);
        }
    }
    for (int i = 0; i < REPORT_SNAPSHOTS; i++) free(report->snapshots[i].lag);
    free(report);
}

int report_member(Report *report, const char *name)
{
    char safe[256];

    if (!report || !name) return -1;
    safe_name(safe, sizeof safe, name);
    for (int i = 0; i < report->member_count; i++)
        if (!strcmp(report->members[i].name, safe)) return i;
    if (report->member_count == REPORT_MEMBERS) return -1;
    snprintf(report->members[report->member_count].name, sizeof report->members[0].name, "%s", safe);
    return report->member_count++;
}

/* A tick is the group's, but its place on each take is that take's own, so the bar and
   rating it carries are written where the member's recording had got to. */
void report_tick(Report *report, double bar, double rating, const double *lag, int len)
{
    if (!report) return;
    if (!(++report->steps % 10)) report_snapshot(report, lag, len);

    for (int m = 0; m < report->member_count; m++) {
        ReportMember *held = &report->members[m];
        int slot = held->take_ms > 0.0 ? (int)(held->take_ms / 100.0) : 0;

        if (slot + 1 > held->tick_alloc) {
            int grown = held->tick_alloc ? held->tick_alloc : 4096;
            double *bars, *ratings;

            while (slot + 1 > grown) grown *= 2;
            bars = realloc(held->bars, (size_t)grown * sizeof *bars);
            if (!bars) return;
            held->bars = bars;
            ratings = realloc(held->ratings, (size_t)grown * sizeof *ratings);
            if (!ratings) return;
            held->ratings = ratings;
            held->tick_alloc = grown;
        }
        for (int i = held->tick_count; i < slot; i++) {
            held->bars[i] = held->tick_count ? held->bars[held->tick_count - 1] : bar;
            held->ratings[i] = held->tick_count ? held->ratings[held->tick_count - 1] : rating;
        }
        held->bars[slot] = bar;
        held->ratings[slot] = rating;
        if (slot + 1 > held->tick_count) held->tick_count = slot + 1;
    }
}

static void report_snapshot(Report *report, const double *lag, int len)
{
    ReportSnapshot *slot;
    int index;

    if (!report || !lag || len <= 0) return;
    if (report->snapshot_count && report->snapshots[report->snapshot_head].len != len) return;

    if (report->snapshot_count == REPORT_SNAPSHOTS) {
        index = report->snapshot_head;
        report->snapshot_head = (report->snapshot_head + 1) % REPORT_SNAPSHOTS;
    } else {
        index = (report->snapshot_head + report->snapshot_count) % REPORT_SNAPSHOTS;
        report->snapshot_count++;
    }
    slot = &report->snapshots[index];
    if (!slot->lag) {
        slot->lag = malloc((size_t)len * sizeof *slot->lag);
        if (!slot->lag) {
            report->snapshot_count--;
            return;
        }
    }
    for (int i = 0; i < len; i++) slot->lag[i] = (float)lag[i];
    slot->len = len;
    for (int m = 0; m < report->member_count; m++)
        report->members[m].snap_at[index] = report->members[m].take_ms;
}

/* One peak's snapshot, kept in a ring so a long session holds the most recent peaks
   without growing. Nothing here is recomputed: the buffer is the analyzer's own
   `PeakResult.snapshot`, taken before the peak was added to it. */
static void report_peak(ReportMember *member, double key, double at, double score,
                        const double *values, const Qualifier *quals, int count, int len,
                        double base)
{
    ReportPeak *slot;
    int full, index;

    if (!member || !values || len <= 0 || len > BUFFER_LEN) return;
    if (member->peak_count && member->peaks[member->peak_head].len != len) return;
    /* Every band reports the same moment as its own peak, so one key is one entry. */
    if (member->peak_count) {
        int last = (member->peak_head + member->peak_count - 1) % REPORT_SNAPSHOTS;

        if (fabs(member->peaks[last].key - key) < 0.5) return;
    }

    full = member->peak_count == REPORT_SNAPSHOTS;
    index = full ? member->peak_head : (member->peak_head + member->peak_count) % REPORT_SNAPSHOTS;
    slot = &member->peaks[index];
    if (!slot->values) {
        slot->values = malloc((size_t)len * sizeof *slot->values);
        if (!slot->values) return;
    }
    if (count > slot->cap) {
        ReportQualifier *bigger = realloc(slot->quals, (size_t)count * sizeof *bigger);

        if (!bigger) return;
        slot->quals = bigger;
        slot->cap = count;
    }
    for (int i = 0; i < len; i++) slot->values[i] = (float)values[i];
    for (int q = 0; q < count; q++) {
        slot->quals[q].ms = base + quals[q].ms;
        slot->quals[q].orig = base + quals[q].orig_ms;
        slot->quals[q].val = quals[q].val;
    }
    slot->count = count;
    slot->key = key;
    slot->at = at;
    slot->score = score;
    slot->len = len;
    if (full) member->peak_head = (member->peak_head + 1) % REPORT_SNAPSHOTS;
    else member->peak_count++;
}

/* A qualifier's times are relative to the peak, which is on the analyzer's clock; the
   take starts `offset_ms` into that clock, so the mark lands on the member's own
   recording whether the analyzer has had to skip or not. */
void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk, double end_ms,
                  int len)
{
    ReportMember *held;

    if (!report || !chunk || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    held->offset_ms = held->take_ms - end_ms;
    report->tolerance = chunk->tolerance;

    for (int p = 0; p < chunk->peak_list.num_peaks; p++) {
        const PeakResult *peak = &chunk->peak_list.peaks[p];
        double key_base = peak->time * 1000.0, base = key_base + held->offset_ms;

        if (!report->score_seen) {
            report->score_seen = 1;
            report->score_min = report->score_max = peak->total_score;
        }
        if (peak->total_score < report->score_min) report->score_min = peak->total_score;
        if (peak->total_score > report->score_max) report->score_max = peak->total_score;
        report_peak(held, key_base, base, peak->total_score, peak->snapshot, peak->qualifiers,
                    peak->num_qualifiers, len, base);

        for (int q = 0; q < peak->num_qualifiers; q++) {
            if (held->mark_count == held->mark_alloc) {
                int grown = held->mark_alloc ? held->mark_alloc * 2 : 256;
                ReportMark *bigger = realloc(held->marks, (size_t)grown * sizeof *bigger);

                if (!bigger) return;
                held->marks = bigger;
                held->mark_alloc = grown;
            }
            ReportMark *mark = &held->marks[held->mark_count++];
            mark->key = key_base + peak->qualifiers[q].orig_ms;
            mark->ms = base + peak->qualifiers[q].ms;
            mark->orig = base + peak->qualifiers[q].orig_ms;
            mark->at = mark->orig;
            mark->val = peak->qualifiers[q].val;
        }
    }
}

static void write_samples(Report *report, ReportMember *held, const float *samples, int frames,
                          int rate)
{
    if (!held->wav) {
        char folder[1400], root[1024], take[1400];

        snprintf(root, sizeof root, "%s", report->folder);
        snprintf(take, sizeof take, "%s/%s/recording.wav", root, held->name);
        snprintf(folder, sizeof folder, "%s/%s", root, held->name);
        make_dirs(folder);
        held->wav = open_file(take, "wb");
        if (!held->wav) return;
        memcpy(held->take, take, sizeof held->take);
        write_wav_header(held->wav, rate);
    }

    for (int i = 0; i < frames; i++) {
        short value = (short)lrintf(fmaxf(-1.0f, fminf(1.0f, samples[i])) * 32767.0f);
        fwrite(&value, 2, 1, held->wav);
    }
    held->wav_frames += frames;
}

void report_take(Report *report, int member, const float *samples, int frames, int rate)
{
    ReportMember *held;

    if (!report || !samples || frames <= 0 || rate <= 0) return;
    if (member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    held->rate = rate;
    held->take_ms += (double)frames * 1000.0 / (double)rate;

    /* The palette already holds this audio, so the member only follows the clock and
       leaves the file where the take wrote it. */
    if (held->palette[0]) return;

    /* Until a song names the folder the take has nowhere to go, so it is kept for the
       moment the folder appears rather than leaving one beside the program. */
    if (!report->folder[0]) {
        if (held->pending_count + (long long)frames > held->pending_alloc) {
            long long grown = held->pending_alloc ? held->pending_alloc : 65536;
            float *bigger;

            while (grown < held->pending_count + (long long)frames) grown *= 2;
            bigger = realloc(held->pending, (size_t)grown * sizeof *bigger);
            if (!bigger) return;
            held->pending = bigger;
            held->pending_alloc = grown;
        }
        memcpy(held->pending + held->pending_count, samples, (size_t)frames * sizeof *samples);
        held->pending_count += frames;
        return;
    }

    write_samples(report, held, samples, frames, rate);
}

/* The take's palette is the member's own audio, so nothing is recorded a second time. */
void report_palette(Report *report, int member, const wchar_t *file)
{
    ReportMember *held;

    if (!report || !file || !file[0] || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    if (!wcscmp(held->palette, file)) return;
    wcsncpy(held->palette, file, 1399);
    free(held->pending);
    held->pending = NULL;
    held->pending_count = held->pending_alloc = 0;

    /* A take of the moment before the palette opened is not the member's audio, so it
       is dropped rather than left beside the palette as a file of its own. */
    if (held->wav) {
        wchar_t wide[2200];

        close_wav(held);
        wide_path(held->take, wide, 2200, 1);
        if (wide[0]) _wremove(wide);
        held->take[0] = 0;
        held->wav_frames = 0;
    }
}

int report_member_file(Report *report, const wchar_t *file)
{
    char name[256];
    const wchar_t *base;
    char *dot;

    if (!report || !file) return -1;
    base = wcsrchr(file, L'\\');
    narrow_path(base ? base + 1 : file, name, sizeof name);
    dot = strrchr(name, '.');
    if (dot) *dot = 0;
    return report_member(report, name);
}

/* The take's own envelope: a min/max pair every two milliseconds, capped so a long
   session stays a file the page can hold. */
static int read_envelope(const char *path, int rate, double **lows, double **highs)
{
    FILE *file = open_file(path, "rb");
    long size, count, buckets, step, used = 0;

    *lows = *highs = NULL;
    if (!file) return 0;
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    count = (size - WAV_HEADER) / 2;
    if (count <= 0 || rate <= 0) {
        fclose(file);
        return 0;
    }
    buckets = (long)(count * 500.0 / rate);
    if (buckets < 1500) buckets = 1500;
    if (buckets > 300000) buckets = 300000;
    step = count / buckets;
    if (step < 1) step = 1;
    *lows = malloc((size_t)buckets * sizeof **lows);
    *highs = malloc((size_t)buckets * sizeof **highs);
    if (!*lows || !*highs) {
        free(*lows);
        free(*highs);
        *lows = *highs = NULL;
        fclose(file);
        return 0;
    }
    fseek(file, WAV_HEADER, SEEK_SET);
    for (long start = 0; start < count && used < buckets; start += step) {
        short sample, low = 32767, high = -32768;

        for (long i = start; i < start + step && i < count; i++) {
            if (fread(&sample, 2, 1, file) != 1) break;
            if (sample < low) low = sample;
            if (sample > high) high = sample;
        }
        (*lows)[used] = round(low / 32768.0 * 10000.0) / 10000.0;
        (*highs)[used] = round(high / 32768.0 * 10000.0) / 10000.0;
        used++;
    }
    fclose(file);
    return (int)used;
}

static void write_number(FILE *file, double value)
{
    fprintf(file, "%.4f", value);
}

static int compare_marks(const void *a, const void *b)
{
    double left = ((const ReportMark *)a)->key, right = ((const ReportMark *)b)->key;

    return left < right ? -1 : left > right;
}

/* The peak the analyzers scored more than once is one mark, with its strongest score. */
static int collect_marks(ReportMark *marks, int total)
{
    int kept = 0;

    for (int i = 0; i < total; i++) {
        if (kept && fabs(marks[i].key - marks[kept - 1].key) < 0.5) {
            if (fabs(marks[i].val) > fabs(marks[kept - 1].val)) marks[kept - 1] = marks[i];
            continue;
        }
        marks[kept++] = marks[i];
    }
    return kept;
}

static const char BASE64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* The snapshots are one stream, so a float that straddles two of them still makes
   one group of four characters rather than a padding the page stops decoding at. */
static void write_base64(FILE *file, const float *const *buffers, const int *lens, int count)
{
    unsigned char pending[3];
    int held = 0;

    for (int s = 0; s < count; s++) {
        const unsigned char *bytes = (const unsigned char *)buffers[s];
        size_t total = (size_t)lens[s] * sizeof(float);

        for (size_t i = 0; i < total; i++) {
            pending[held++] = bytes[i];
            if (held < 3) continue;
            unsigned chunk = (unsigned)pending[0] << 16 | (unsigned)pending[1] << 8 | pending[2];
            fputc(BASE64[(chunk >> 18) & 63], file);
            fputc(BASE64[(chunk >> 12) & 63], file);
            fputc(BASE64[(chunk >> 6) & 63], file);
            fputc(BASE64[chunk & 63], file);
            held = 0;
        }
    }
    if (held) {
        unsigned chunk = (unsigned)pending[0] << 16 | (held > 1 ? (unsigned)pending[1] << 8 : 0);
        fputc(BASE64[(chunk >> 18) & 63], file);
        fputc(BASE64[(chunk >> 12) & 63], file);
        fputc(held > 1 ? BASE64[(chunk >> 6) & 63] : '=', file);
        fputc('=', file);
    }
}

/* The lag snapshots and the peaks' own buffers are two streams in one file: the lag
   view needs a buffer at any moment and the history view needs the one each score was
   taken against, with the score and the qualifiers that came with it. */
static void write_buffers(const char *folder, const ReportSnapshot *snaps, const double *times,
                          int snap_count, const ReportPeak *peaks, int peak_count)
{
    char path[1500];
    FILE *file;
    const float *arrays[REPORT_SNAPSHOTS];
    int lens[REPORT_SNAPSHOTS];
    int len = snap_count ? snaps[0].len : (peak_count ? peaks[0].len : 0);

    if (!snap_count && !peak_count) return;
    snprintf(path, sizeof path, "%s/buffers.js", folder);
    file = open_file(path, "wb");
    if (!file) return;
    fprintf(file, "window.reportBuffers={\"len\":%d,\"times\":[", len);
    for (int i = 0; i < snap_count; i++) {
        if (i) fputc(',', file);
        write_number(file, times[i]);
    }
    fprintf(file, "],\"lag\":\"");
    for (int i = 0; i < snap_count; i++) {
        arrays[i] = snaps[i].lag;
        lens[i] = snaps[i].len;
    }
    write_base64(file, arrays, lens, snap_count);
    fprintf(file, "\",\"peaks\":{\"count\":%d,\"times\":[", peak_count);
    for (int i = 0; i < peak_count; i++) {
        if (i) fputc(',', file);
        write_number(file, peaks[i].at);
    }
    fprintf(file, "],\"scores\":[");
    for (int i = 0; i < peak_count; i++) {
        if (i) fputc(',', file);
        write_number(file, peaks[i].score);
    }
    fprintf(file, "],\"history\":\"");
    for (int i = 0; i < peak_count; i++) {
        arrays[i] = peaks[i].values;
        lens[i] = peaks[i].len;
    }
    write_base64(file, arrays, lens, peak_count);
    fprintf(file, "\",\"quals\":[");
    for (int i = 0; i < peak_count; i++) {
        if (i) fputc(',', file);
        fputc('[', file);
        for (int q = 0; q < peaks[i].count; q++) {
            if (q) fputc(',', file);
            fputc('[', file);
            write_number(file, peaks[i].quals[q].ms);
            fputc(',', file);
            write_number(file, peaks[i].quals[q].orig);
            fprintf(file, ",%.6f]", peaks[i].quals[q].val);
        }
        fputc(']', file);
    }
    fprintf(file, "]}}");
    fclose(file);
}

static void write_member(Report *report, ReportMember *member, const ReportSnapshot *order,
                         const double *snap_times, int snapshot_count)
{
    char folder[1400], path[1500], audio[1500] = "", envelope[1500] = "";
    double *lows = NULL, *highs = NULL;
    int points;

    /* A member with a palette is played from that file where the take left it, rather
       than from a copy of it inside the report. */
    if (member->palette[0]) {
        size_t root = wcslen(report->root);

        if (root && !_wcsnicmp(member->palette, report->root, root)) {
            char rest[1300];

            narrow_path(member->palette + root, rest, sizeof rest);
            for (char *c = rest; *c; c++) if (*c == '\\') *c = '/';
            snprintf(audio, sizeof audio, "../../../%s", rest + (rest[0] == '/'));
        }
        narrow_path(member->palette, envelope, sizeof envelope);
    } else if (member->take[0]) {
        snprintf(audio, sizeof audio, "recording.wav");
        snprintf(envelope, sizeof envelope, "%s", member->take);
    }
    points = envelope[0] ? read_envelope(envelope, member->rate, &lows, &highs) : 0;
    ReportMark *marks = NULL;
    ReportPeak peaks[REPORT_SNAPSHOTS];
    int kept = 0;
    FILE *file;

    snprintf(folder, sizeof folder, "%s/%s", report->folder, member->name);
    make_dirs(folder);
    if (!member->page) {
        snprintf(path, sizeof path, "%s/report.html", folder);
        file = open_file(path, "wb");
        if (file) {
            fwrite(REPORT_PAGE, 1, strlen(REPORT_PAGE), file);
            fclose(file);
            member->page = 1;
        }
    }
    /* The ring holds the newest peaks, so it is read from its oldest entry out: the
       page finds a peak by its time, which only works in the order they happened. */
    for (int p = 0; p < member->peak_count; p++)
        peaks[p] = member->peaks[(member->peak_head + p) % REPORT_SNAPSHOTS];
    write_buffers(folder, order, snap_times, snapshot_count, peaks, member->peak_count);

    marks = malloc((size_t)(member->mark_count + 1) * sizeof *marks);
    if (marks) {
        memcpy(marks, member->marks, (size_t)member->mark_count * sizeof *marks);
        qsort(marks, (size_t)member->mark_count, sizeof *marks, compare_marks);
        kept = collect_marks(marks, member->mark_count);
    }

    snprintf(path, sizeof path, "%s/report_data.js", folder);
    file = open_file(path, "wb");
    if (!file) {
        free(lows);
        free(highs);
        free(marks);
        return;
    }
    fprintf(file, "window.reportData={\"title\":\"%s\",\"member\":\"%s\",\"instance\":\"%s\","
                  "\"total_dur_s\":", member->name, member->name, report->instance);
    write_number(file, member->take_ms > 0.0 ? member->take_ms / 1000.0 : report_clock(report) / 1000.0);
    /* Each member is analyzed at its own rate, so the buffer's frame is that rate's. */
    int rate = member->rate ? member->rate : report->rate;

    fprintf(file, ",\"timeline_step_ms\":100,\"sample_rate\":%d,\"frame_duration_ms\":", rate);
    fprintf(file, "%.6f", rate ? 1000.0 * (rate / 1000) / rate : 1.0);
    fprintf(file, ",\"tolerance_ms\":");
    write_number(file, report->tolerance);
    fprintf(file, ",\"score_min\":%.6f,\"score_max\":%.6f", report->score_min, report->score_max);
    fprintf(file, ",\"audio\":\"%s\"", audio);
    fprintf(file, ",\"waveform_min\":[");
    for (int i = 0; i < points; i++) fprintf(file, i ? ",%.4f" : "%.4f", lows[i]);
    fprintf(file, "],\"waveform_max\":[");
    for (int i = 0; i < points; i++) fprintf(file, i ? ",%.4f" : "%.4f", highs[i]);
    fprintf(file, "],\"bar\":[");
    for (int i = 0; i < member->tick_count; i++) {
        if (i) fputc(',', file);
        write_number(file, member->bars[i]);
    }
    fprintf(file, "],\"rating\":[");
    for (int i = 0; i < member->tick_count; i++) {
        if (i) fputc(',', file);
        write_number(file, member->ratings[i]);
    }
    fprintf(file, "],\"marks\":[");
    for (int i = 0; i < kept; i++) {
        fprintf(file, "%s{\"at\":", i ? "," : "");
        write_number(file, marks[i].at);
        fprintf(file, ",\"ms\":");
        write_number(file, marks[i].ms);
        fprintf(file, ",\"orig\":");
        write_number(file, marks[i].orig);
        fprintf(file, ",\"val\":%.6f}", marks[i].val);
    }
    fprintf(file, "]};");
    fclose(file);
    free(lows);
    free(highs);
    free(marks);
}

static const char INDEX_PAGE[] =
    "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"UTF-8\">\n"
    "<title>Restless Virtuoso Reports</title>\n<style>\n"
    "    body { font-family: 'Segoe UI', sans-serif; background: #f8f9fa; color: #2c3e50; padding: 20px; }\n"
    "    .container { max-width: 900px; margin: 0 auto; background: #fff; padding: 25px; border-radius: 10px; box-shadow: 0 4px 15px rgba(0,0,0,0.1); }\n"
    "    h1 { margin-top: 0; border-bottom: 2px solid #ecf0f1; padding-bottom: 10px; }\n"
    "    p { color: #7f8c8d; font-size: 14px; margin: 4px 0; }\n"
    "    li { margin: 8px 0; font-size: 16px; }\n"
    "</style>\n</head>\n<body><div class=\"container\"><h1>Restless Virtuoso Reports</h1>%s<ul>%s</ul></div></body>\n</html>\n";

static void write_index(Report *report)
{
    char path[1500], lines[512], links[8192] = "";

    snprintf(lines, sizeof lines, "<p>Instance: %s</p><p>Duration: %.2fs</p>",
             report->kind, report_clock(report) / 1000.0);
    for (int i = 0; i < report->member_count; i++) {
        char entry[600];

        snprintf(entry, sizeof entry, "<li><a href=\"%s/report.html\">%s</a></li>",
                 report->members[i].name, report->members[i].name);
        if (strlen(links) + strlen(entry) < sizeof links)
            strcat(links, entry);
    }
    snprintf(path, sizeof path, "%s/index.html", report->folder);
    FILE *    file = open_file(path, "wb");
    if (!file) return;
    fprintf(file, INDEX_PAGE, lines, links);
    fclose(file);
}

static void write_all(Report *report)
{
    ReportSnapshot order[REPORT_SNAPSHOTS];
    double times[REPORT_SNAPSHOTS];

    for (int i = 0; i < report->snapshot_count; i++)
        order[i] = report->snapshots[(report->snapshot_head + i) % REPORT_SNAPSHOTS];
    for (int i = 0; i < report->member_count; i++) {
        for (int s = 0; s < report->snapshot_count; s++)
            times[s] = report->members[i].snap_at[(report->snapshot_head + s) % REPORT_SNAPSHOTS];
        write_member(report, &report->members[i], order, times, report->snapshot_count);
    }
    write_index(report);
}

/* The takes end together: the block that lands on the last of the session is shorter
   than the rest, so a take is topped up with silence to the clock every page is drawn
   on rather than finishing a little early. */
static void pad_take(Report *report, int index)
{
    static const float zeros[1024];
    ReportMember *member = &report->members[index];
    double clock = report_clock(report);

    if (!member->wav || member->rate <= 0 || member->take_ms <= 0.0) return;
    while (member->take_ms + 0.01 < clock) {
        double left = (clock - member->take_ms) * (double)member->rate / 1000.0;
        int count = left > 1024.0 ? 1024 : (int)left;

        if (count < 1) count = 1;
        report_take(report, index, zeros, count, member->rate);
    }
}

void report_take_track(Report *report, int member, const float *samples, unsigned channels,
                       unsigned long long frames, long long first, long long last, int rate)
{
    float mono[4096];

    if (!report || !samples || member < 0 || !channels || !frames) return;
    if (first < 0) first = 0;
    if (last > (long long)frames) last = (long long)frames;
    if (first == last) return;
    if (last < first) {
        report_take_track(report, member, samples, channels, frames, first, (long long)frames, rate);
        if (last > 0) report_take_track(report, member, samples, channels, frames, 0, last, rate);
        return;
    }

    for (long long at = first; at < last;) {
        int count = (int)(last - at < 4096 ? last - at : 4096);

        for (int i = 0; i < count; i++) {
            size_t index = (size_t)(at + i) * channels;
            float value = samples[index];

            for (unsigned c = 1; c < channels; c++) value = (value + samples[index + c]) * 0.5f;
            mono[i] = value;
        }
        report_take(report, member, mono, count, rate);
        at += count;
    }
}

int report_finish(Report *report)
{
    if (!report) return -1;
    /* A session that never played a song still gets its report, beside the program. */
    use_folder(report, NULL);
    for (int i = 0; i < report->member_count; i++) pad_take(report, i);
    for (int i = 0; i < report->member_count; i++) close_wav(&report->members[i]);
    write_all(report);
    copy_log();
    report_close(report);
    return 0;
}
