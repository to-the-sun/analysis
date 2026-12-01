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

/* A file is written beside its own name and only moved into place once it is whole, so a
   report that is cut short leaves the pages it finished and never a half-written one. */
static int move_into_place(const char *part, const char *path)
{
#ifdef _WIN32
    wchar_t from[2200], to[2200];

    wide_path(part, from, 2200, 1);
    wide_path(path, to, 2200, 1);
    if (!from[0] || !to[0]) return 0;
    return MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(part, path) == 0;
#endif
}

static FILE *open_part(const char *path, char *part, size_t size)
{
    snprintf(part, size, "%s.part", path);
    return open_file(part, "wb");
}

static int close_part(FILE *file, const char *part, const char *path)
{
    if (fclose(file)) return 0;
    return move_into_place(part, path);
}

/* The run's log, written from restless_virtuoso.c. */
void log_error(const char *format, ...);

#define WAV_HEADER 44
#define REPORT_MARKS 2048           /* peaks kept per member before every other one goes */

/* The lag histogram, sampled once a second for the lag view: the seconds each lag was the
   group's high point. It is the group's, so it is taken once; each member reads it at
   whatever point its own take had reached. */
typedef struct {
    unsigned short *lag;
    int len;
} ReportSnapshot;

/* A qualifier as the analyzer scored it, placed on the member's take. */
typedef struct {
    double ms, orig, val;
} ReportQualifier;

/* One peak as the analyzer scored it: where it snapped, the score it earned and the
   qualifiers it was scored on, each sitting on the high point it snapped to. These are
   small, so a member keeps every peak its take had. */
typedef struct {
    double at, score;
    ReportQualifier *quals;
    int count, cap;
} ReportMark;

/* The group buffer as it stood at one peak. Large, so a member keeps one per stretch of
   its take and every peak reads the one kept nearest its own time. */
typedef struct {
    double at;
    float *values;
    int len;
} ReportPeak;

typedef struct {
    char name[256], take[1400];
    FILE *wav;
    long wav_frames;
    float *pending;     /* the take's audio until its song names the folder */
    long long pending_count, pending_alloc;
    double take_ms;     /* the take's own length, which is the timeline it is read on */
    double offset_ms;   /* where the take starts on the analyzer's clock */
    int rate, page;
    /* A member's own analyzer scores its own audio, so its peaks are its own: two
       members share nothing but the session's clock. */
    ReportMark *marks;                  /* every peak, in order */
    int mark_count, mark_alloc;
    ReportPeak peaks[REPORT_SNAPSHOTS]; /* the buffers kept, one per stretch */
    int peak_count;
    double peak_step;   /* how much of the take one kept buffer covers */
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
    int rate, stems;
    double tolerance;
    ReportMember members[REPORT_MEMBERS];
    int member_count, steps;
    ReportSnapshot snapshots[REPORT_SNAPSHOTS];
    int snapshot_count, snapshot_head, score_seen;
    double score_min, score_max;
};

static void report_snapshot(Report *report, const int *histogram, int len);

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

/* The project a song's [stems] or [palettes] folder belongs to, which is the folder its
   [reports] sit beside, with no separator or repeated component on the way there. */
static void song_root(const wchar_t *base, wchar_t *out, size_t size)
{
    wchar_t *last;
    size_t length;

    wcsncpy(out, base, size - 1);
    out[size - 1] = 0;
    length = wcslen(out);
    while (length > 3 && (out[length - 1] == L'\\' || out[length - 1] == L'/') &&
           out[length - 2] != L':')
        length--;
    out[length] = 0;
    last = wcsrchr(out, L'\\');
    if (last && (!_wcsicmp(last + 1, L"[stems]") || !_wcsicmp(last + 1, L"[palettes]"))) *last = 0;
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
    if (base && base[0]) song_root(base, root, 1024);
    else if (GetModuleFileNameW(NULL, root, 1023) && (last = wcsrchr(root, L'\\'))) *last = 0;

    length = wcslen(root);
    swprintf(folder, 1200, L"%ls%ls[reports]\\%04d-%02d-%02d-%02d-%02d-%02d_%ls_%lu",
             root, length && (root[length - 1] == L'\\' || root[length - 1] == L'/') ? L"" : L"\\",
             report->started.wYear, report->started.wMonth, report->started.wDay,
             report->started.wHour, report->started.wMinute, report->started.wSecond,
             report->stems ? L"stems" : L"instrument",
             (unsigned long)GetCurrentProcessId());
    narrow_path(folder, narrow, sizeof narrow);
    snprintf(report->folder, sizeof report->folder, "%s", narrow);
    wcscpy(report->root, root);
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
    if (report) report->stems = stems;
    return report;
}

/* The session's report, kept on the song it is inside: `song` is the take's own folder
   and `base` the folder of the song it is jamming into, either nothing while none is
   playing. Its own folder is made the first time a song is known, so an instance that
   started on its own still lands in that song's [reports], and beside the program once
   it has played no song for REPORT_WAIT_MS. */
Report *report_session(Report *report, const wchar_t *song, const wchar_t *base, int stems,
                       int rate)
{
    if (!report) {
        if (rate <= 0) return NULL;
        report = open_session(stems, rate);
        if (!report) return NULL;
    }
    if (song && song[0]) wcsncpy(report->song, song, 1023);
    else if (base && base[0]) wcsncpy(report->song, base, 1023);
    if (report->song[0]) {
        /* Every song it plays into keeps its own report: the one it leaves goes down as
           it moves on, and the next one starts in the new song's [reports]. */
        wchar_t root[1024];

        song_root(report->song, root, 1024);
        if (report->root[0] && _wcsicmp(report->root, root)) {
            report_finish(report);
            report = open_session(stems, rate);
            if (!report) return NULL;
            wcsncpy(report->song, song && song[0] ? song : base, 1023);
            report->song[1023] = 0;
        }
        use_folder(report, report->song);
    } else if (GetTickCount64() - report->opened >= REPORT_WAIT_MS) use_folder(report, NULL);
    return report;
}

/* A member's history is written out before the next one is built, so its buffers are
   let go as soon as its page holds them. */
static void free_history(ReportMember *member)
{
    for (int p = 0; p < REPORT_SNAPSHOTS; p++) {
        free(member->peaks[p].values);
        member->peaks[p].values = NULL;
        member->peaks[p].len = 0;
    }
    for (int m = 0; m < member->mark_count; m++) free(member->marks[m].quals);
    free(member->marks);
    member->marks = NULL;
    member->mark_count = member->mark_alloc = 0;
    member->peak_count = 0;
}

static void report_close(Report *report)
{
    if (!report) return;
    for (int i = 0; i < report->member_count; i++) {
        close_wav(&report->members[i]);
        free(report->members[i].pending);
        free(report->members[i].bars);
        free(report->members[i].ratings);
        free_history(&report->members[i]);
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
void report_tick(Report *report, double bar, double rating, const int *histogram, int len)
{
    if (!report) return;
    if (!(++report->steps % 10)) report_snapshot(report, histogram, len);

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

static void report_snapshot(Report *report, const int *histogram, int len)
{
    ReportSnapshot *slot;
    int index;

    if (!report || !histogram || len <= 0) return;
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
    for (int i = 0; i < len; i++)
        slot->lag[i] = (unsigned short)(histogram[i] < 0 ? 0 : histogram[i] > 65535 ? 65535 : histogram[i]);
    slot->len = len;
    for (int m = 0; m < report->member_count; m++)
        report->members[m].snap_at[index] = report->members[m].take_ms;
}

/* Every peak the analyzer scores is kept, so a segment shows each transient it found
   rather than one per stretch of the take. Once the list is full it keeps every other
   peak, so a session of any length stays covered from its first moment. */
static void report_mark(ReportMember *member, double at, double score, const Qualifier *quals,
                        int count, double base)
{
    ReportMark *mark;

    if (!member) return;
    if (member->mark_count == REPORT_MARKS) {
        int kept = 0;

        for (int i = 0; i < member->mark_count; i++) {
            if (i % 2) free(member->marks[i].quals);
            else member->marks[kept++] = member->marks[i];
        }
        memset(member->marks + kept, 0,
               (size_t)(member->mark_count - kept) * sizeof *member->marks);
        member->mark_count = kept;
    }
    if (member->mark_count == member->mark_alloc) {
        int grown = member->mark_alloc ? member->mark_alloc * 2 : 256;
        ReportMark *bigger;

        if (grown > REPORT_MARKS) grown = REPORT_MARKS;
        bigger = realloc(member->marks, (size_t)grown * sizeof *bigger);
        if (!bigger) return;
        member->marks = bigger;
        member->mark_alloc = grown;
    }
    mark = &member->marks[member->mark_count];
    memset(mark, 0, sizeof *mark);
    if (count > 0) {
        mark->quals = malloc((size_t)count * sizeof *mark->quals);
        if (!mark->quals) return;
        mark->cap = count;
        for (int q = 0; q < count; q++) {
            mark->quals[q].ms = base + quals[q].ms;
            mark->quals[q].orig = base + quals[q].orig_ms;
            mark->quals[q].val = quals[q].val;
        }
        mark->count = count;
    }
    mark->at = at;
    mark->score = score;
    member->mark_count++;
}

/* The buffer a peak was scored against, kept one per stretch of the take rather than one
   per peak, so the history view covers a take of any length without growing. Nothing here
   is recomputed: the buffer is the analyzer's own `PeakResult.snapshot`, taken before the
   peak was added to it. */
static void report_peak(ReportMember *member, double at, const double *values, int len)
{
    ReportPeak *slot;
    int last, appended = 0;

    if (!member || !values || len <= 0 || len > BUFFER_LEN) return;
    if (!member->peak_step) member->peak_step = 1000.0;
    if (member->peak_count && member->peaks[0].len != len) return;

    /* A stretch that already holds a buffer keeps only the newest one, which is the one
       the history view reads as the playhead passes. */
    last = member->peak_count - 1;
    if (last >= 0 && floor(member->peaks[last].at / member->peak_step) ==
                         floor(at / member->peak_step)) {
        slot = &member->peaks[last];
    } else {
        /* A full ring drops every other entry and doubles the stretch, so a take of any
           length is still covered from its first moment at half the resolution. */
        if (member->peak_count == REPORT_SNAPSHOTS) {
            int kept = 0;

            for (int p = 0; p < member->peak_count; p++) {
                if (p % 2) free(member->peaks[p].values);
                else member->peaks[kept++] = member->peaks[p];
            }
            memset(member->peaks + kept, 0,
                   (size_t)(member->peak_count - kept) * sizeof *member->peaks);
            member->peak_count = kept;
            member->peak_step *= 2.0;
        }
        slot = &member->peaks[member->peak_count];
        appended = 1;
    }
    if (!slot->values) {
        slot->values = malloc((size_t)len * sizeof *slot->values);
        if (!slot->values) return;
    }
    for (int i = 0; i < len; i++) slot->values[i] = (float)values[i];
    slot->at = at;
    slot->len = len;
    if (appended) member->peak_count++;
}

/* A peak's qualifier times are relative to the peak, which is on the analyzer's clock;
   the take starts `offset_ms` into that clock, so they land on the member's own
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
        double base = peak->time * 1000.0 + held->offset_ms;

        if (!report->score_seen) {
            report->score_seen = 1;
            report->score_min = report->score_max = peak->total_score;
        }
        if (peak->total_score < report->score_min) report->score_min = peak->total_score;
        if (peak->total_score > report->score_max) report->score_max = peak->total_score;
        report_mark(held, base, peak->total_score, peak->qualifiers, peak->num_qualifiers, base);
        report_peak(held, base, peak->snapshot, len);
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

/* The instance's own audio is one take, recorded as it plays like any other member's. */
int report_own(Report *report)
{
    return report ? report_member(report, "palette") : -1;
}

/* A copy of a stem belongs to a member of its own, except in an instrument instance,
   which reports only the take it plays: the song it jams into is the stems instance's. */
int report_copy(Report *report, const wchar_t *file)
{
    if (!report || !report->stems) return -1;
    return file ? report_member_file(report, file) : report_member(report, "stem");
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

static const char BASE64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* The snapshots are one stream, so a float that straddles two of them still makes
   one group of four characters rather than a padding the page stops decoding at. The
   characters are gathered into whole buffers before they are written: a session's history
   runs to tens of megabytes, and a character at a time is what kept a report from
   finishing inside the seconds a console close leaves. */
static void write_base64(FILE *file, const void *const *buffers, const int *lens, int count,
                         size_t width)
{
    char out[16384];
    int used = 0;
    unsigned char pending[3];
    int held = 0;

    for (int s = 0; s < count; s++) {
        const unsigned char *bytes = (const unsigned char *)buffers[s];
        size_t total = (size_t)lens[s] * width;

        for (size_t i = 0; i < total; i++) {
            pending[held++] = bytes[i];
            if (held < 3) continue;
            unsigned chunk = (unsigned)pending[0] << 16 | (unsigned)pending[1] << 8 | pending[2];
            if (used + 4 > (int)sizeof out) {
                fwrite(out, 1, (size_t)used, file);
                used = 0;
            }
            out[used++] = BASE64[(chunk >> 18) & 63];
            out[used++] = BASE64[(chunk >> 12) & 63];
            out[used++] = BASE64[(chunk >> 6) & 63];
            out[used++] = BASE64[chunk & 63];
            held = 0;
        }
    }
    if (held) {
        unsigned chunk = (unsigned)pending[0] << 16 | (held > 1 ? (unsigned)pending[1] << 8 : 0);
        if (used + 4 > (int)sizeof out) {
            fwrite(out, 1, (size_t)used, file);
            used = 0;
        }
        out[used++] = BASE64[(chunk >> 18) & 63];
        out[used++] = BASE64[(chunk >> 12) & 63];
        out[used++] = held > 1 ? BASE64[(chunk >> 6) & 63] : '=';
        out[used++] = '=';
    }
    if (used) fwrite(out, 1, (size_t)used, file);
}

/* The lag snapshots and the peaks' own buffers are two streams in one file: the lag
   view needs a buffer at any moment, the history view needs the one each peak was scored
   against with the score and the qualifiers that came with it, and every peak is listed
   whether or not a buffer of its own was kept. */
static int write_buffers(const char *folder, const ReportSnapshot *snaps, const double *times,
                         int snap_count, const ReportMember *member)
{
    char path[1500], part[1520];
    FILE *file;
    const void *arrays[REPORT_SNAPSHOTS];
    int lens[REPORT_SNAPSHOTS], buffer[REPORT_MARKS];
    int marks = member->mark_count, peak_count = member->peak_count, next = 0;
    int len = snap_count ? snaps[0].len : (peak_count ? member->peaks[0].len : 0);

    if (!snap_count && !peak_count && !marks) return 1;
    /* The peaks and the buffers only ever move forward, so one pass over both puts each
       peak against the buffer kept nearest its own time. */
    for (int i = 0; i < marks; i++) {
        while (next < peak_count && member->peaks[next].at <= member->marks[i].at) next++;
        buffer[i] = next - 1;
    }

    snprintf(path, sizeof path, "%s/buffers.js", folder);
    file = open_part(path, part, sizeof part);
    if (!file) {
        log_error("Could not write '%s'.\n", path);
        return 0;
    }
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
    write_base64(file, arrays, lens, snap_count, sizeof *snaps[0].lag);
    fprintf(file, "\",\"peaks\":{\"count\":%d,\"times\":[", marks);
    for (int i = 0; i < marks; i++) {
        if (i) fputc(',', file);
        write_number(file, member->marks[i].at);
    }
    fprintf(file, "],\"scores\":[");
    for (int i = 0; i < marks; i++) {
        if (i) fputc(',', file);
        write_number(file, member->marks[i].score);
    }
    fprintf(file, "],\"buffer\":[");
    for (int i = 0; i < marks; i++) {
        if (i) fputc(',', file);
        fprintf(file, "%d", buffer[i]);
    }
    fprintf(file, "],\"history\":\"");
    for (int i = 0; i < peak_count; i++) {
        arrays[i] = member->peaks[i].values;
        lens[i] = member->peaks[i].len;
    }
    write_base64(file, arrays, lens, peak_count, sizeof *member->peaks[0].values);
    fprintf(file, "\",\"quals\":[");
    for (int i = 0; i < marks; i++) {
        if (i) fputc(',', file);
        fputc('[', file);
        for (int q = 0; q < member->marks[i].count; q++) {
            if (q) fputc(',', file);
            fputc('[', file);
            write_number(file, member->marks[i].quals[q].ms);
            fputc(',', file);
            write_number(file, member->marks[i].quals[q].orig);
            fprintf(file, ",%.6f]", member->marks[i].quals[q].val);
        }
        fputc(']', file);
    }
    fprintf(file, "]}}");
    if (!close_part(file, part, path)) {
        log_error("Could not write '%s'.\n", path);
        return 0;
    }
    return 1;
}

static int write_member(Report *report, ReportMember *member, const ReportSnapshot *order,
                        const double *snap_times, int snapshot_count)
{
    char folder[1400], path[1500], part[1520], envelope[1500] = "";
    double *lows = NULL, *highs = NULL;
    int points, ok = 1;
    FILE *file;

    if (member->take[0]) snprintf(envelope, sizeof envelope, "%s", member->take);
    points = envelope[0] ? read_envelope(envelope, member->rate, &lows, &highs) : 0;
    if (envelope[0] && !points) log_error("Could not read '%s'.\n", envelope);

    snprintf(folder, sizeof folder, "%s/%s", report->folder, member->name);
    make_dirs(folder);
    if (!member->page) {
        snprintf(path, sizeof path, "%s/report.html", folder);
        file = open_part(path, part, sizeof part);
        if (file) {
            fwrite(REPORT_PAGE, 1, strlen(REPORT_PAGE), file);
            if (!close_part(file, part, path)) log_error("Could not write '%s'.\n", path);
            else member->page = 1;
        } else log_error("Could not write '%s'.\n", path);
    }
    if (!write_buffers(folder, order, snap_times, snapshot_count, member)) ok = 0;

    snprintf(path, sizeof path, "%s/report_data.js", folder);
    file = open_part(path, part, sizeof part);
    if (!file) {
        log_error("Could not write '%s'.\n", path);
        free(lows);
        free(highs);
        return 0;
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
    fprintf(file, ",\"audio\":\"%s\"", member->take[0] ? "recording.wav" : "");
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
    fprintf(file, "]};");
    if (!close_part(file, part, path)) {
        log_error("Could not write '%s'.\n", path);
        ok = 0;
    }
    free(lows);
    free(highs);
    return ok;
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
    char path[1500], part[1520], lines[512], links[8192] = "";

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
    FILE *    file = open_part(path, part, sizeof part);
    if (!file) {
        log_error("Could not write '%s'.\n", path);
        return;
    }
    fprintf(file, INDEX_PAGE, lines, links);
    if (!close_part(file, part, path)) log_error("Could not write '%s'.\n", path);
}

/* Every member's page is its own files and the snapshots they all draw from are only
   read, so the members can go down at once: a session's history runs to hundreds of
   megabytes and a console close leaves a few seconds for all of it. */
typedef struct {
    Report               *report;
    const ReportSnapshot *order;
} ReportPass;

static volatile LONG passNext;
static ReportPass    pass;

static DWORD WINAPI pass_worker(void *unused)
{
    (void)unused;
    Report *report = pass.report;
    double  times[REPORT_SNAPSHOTS];

    for (;;) {
        int i = (int)InterlockedIncrement(&passNext);

        if (i >= report->member_count) break;
        for (int s = 0; s < report->snapshot_count; s++)
            times[s] = report->members[i].snap_at[(report->snapshot_head + s) % REPORT_SNAPSHOTS];
        write_member(report, &report->members[i], pass.order, times, report->snapshot_count);
        free_history(&report->members[i]);
    }
    return 0;
}

static void write_all(Report *report)
{
    ReportSnapshot order[REPORT_SNAPSHOTS];
    HANDLE         threads[REPORT_MEMBERS];
    SYSTEM_INFO    info;
    int            started = 0, want;

    /* The index is the smallest part and names every member, so it goes down before the
       pages: a report that is cut short still has a page to open. */
    write_index(report);
    for (int i = 0; i < report->snapshot_count; i++)
        order[i] = report->snapshots[(report->snapshot_head + i) % REPORT_SNAPSHOTS];

    pass.report = report;
    pass.order = order;
    passNext = -1;

    GetSystemInfo(&info);
    want = (int)info.dwNumberOfProcessors - 1;
    if (want > report->member_count) want = report->member_count;
    if (want < 0) want = 0;

    /* The main thread takes a share of the members itself rather than watching, so the
       pages use every core even when a thread cannot be started. */
    while (started < want) {
        threads[started] = CreateThread(NULL, 0, pass_worker, NULL, 0, NULL);
        if (!threads[started]) break;
        started++;
    }
    pass_worker(NULL);
    for (int i = 0; i < started; i++) {
        WaitForSingleObject(threads[i], INFINITE);
        CloseHandle(threads[i]);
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
    for (int i = 0; i < report->member_count; i++) close_wav(&report->members[i]);
    /* The log is the other small part, so it is copied before the members are written. */
    copy_log();
    write_all(report);
    report_close(report);
    return 0;
}
