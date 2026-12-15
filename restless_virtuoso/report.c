/* See report.h. Every peak and every history sample kept here is the reading the
   analyzer gave at the tick it was played, the member's own or the group's, which a
   stems report keeps once for every page. Nothing is recomputed. */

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

/* The run's log and the project's stamp, written from restless_virtuoso.c. */
void log_error(const char *format, ...);
void stamp_folder(const wchar_t *folder);

#define WAV_HEADER 44

typedef struct {
    double at, score, peak;
    int band;
    Qualifier *quals;
    int count, cap;
    float *history;         /* the buffer the peak was scored against */
} ReportMark;

/* One buffer's lag histogram, once a second. */
typedef struct {
    unsigned short *hist;
    double *hist_at, *hist_segment;
    int hist_count, hist_alloc, hist_len;
    double hist_step;
} ReportHistory;

typedef struct {
    char name[256], take[1400], track[256];
    int key;
    FILE *wav;
    long wav_frames;
    float *pending;     /* the take's audio until its song names the folder */
    long long pending_count, pending_alloc;
    double take_ms;     /* the take's own length, which is the timeline it is read on */
    int rate, page;
    /* The self-similarity at every 100 ms of the take, for the reference panel: one
       byte a lag, so a long session still writes a report a page can hold. */
    signed char *curves, *heats;
    /* The peaks the member's own analyzer scored, with the qualifiers they read. */
    ReportMark *marks;
    int mark_count, mark_alloc;
    /* One sample each millisecond of the take: four bands of flux, then four of
       smoothed flux, quantized to sixteen bits. */
    unsigned short *envelopes;
    int envelope_count, envelope_alloc;
    /* The grid the app rates and cuts on: every line's time on the take, and the
       segment the grid walks in from there. */
    double (*bounds)[2];
    int bound_count, bound_alloc;
    /* One rating per line: its time on the take, and the segment's mean peak score. */
    double (*ratings)[2];
    int rating_count, rating_alloc;
    double last_segment;    /* the segment in play at the take's end, ms */
    /* The app's patterns on this take, on the take's own timeline. */
    double (*patterns)[2];
    int pattern_count, pattern_alloc;
    int tick_count, tick_alloc, hist_slot;
    /* The member's self-similarity histogram once a second, as the module counts it. */
    unsigned short *hist;
    double *hist_at;
    int hist_count, hist_alloc;
} ReportMember;

struct Report {
    char folder[1024], kind[32], instance[256];
    wchar_t song[1024], root[1024];
    SYSTEMTIME started;
    ULONGLONG opened;
    int rate, stems, capacity, member_count;
    ReportMember *members;
    ReportMember song_history;  /* the group song's self-similarity, for stems */
    ReportHistory solo, group;  /* the histories the pages' segments come from */
    double tolerance;
    int score_seen;
    double score_min, score_max;
    /* The transcript's patterns for the stems pages: the page each belongs to, its
       start and end in song milliseconds on one pass, and the pass length. */
    int *transcript_members;
    double (*transcript_spans)[2];
    int transcript_count;
    double transcript_pass;
};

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

static Report *report_new(const char *kind, const char *instance, int members, int rate,
                          const SYSTEMTIME *started)
{
    Report *report = calloc(1, sizeof *report);

    if (!report) return NULL;
    report->capacity = members > 0 ? members : 1;
    report->members = calloc((size_t)report->capacity, sizeof *report->members);
    if (!report->members) {
        free(report);
        return NULL;
    }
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
static Report *open_session(int stems, int members, int rate)
{
    SYSTEMTIME now;
    char instance[256];
    Report *report;

    GetLocalTime(&now);
    snprintf(instance, sizeof instance, "%s instance %lu, %04d-%02d-%02d %02d:%02d:%02d",
             stems ? "stems" : "instrument", (unsigned long)GetCurrentProcessId(),
             now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    report = report_new(stems ? "stems" : "instrument", instance, members, rate, &now);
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
                       int members, int rate)
{
    if (!report) {
        if (rate <= 0) return NULL;
        report = open_session(stems, members, rate);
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
            report = open_session(stems, members, rate);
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
    for (int i = 0; i < member->mark_count; i++) {
        free(member->marks[i].quals);
        free(member->marks[i].history);
    }
    free(member->marks);
    free(member->envelopes);
    member->marks = NULL;
    member->mark_count = member->mark_alloc = 0;
    member->envelopes = NULL;
    member->envelope_count = member->envelope_alloc = 0;
    free(member->curves);
    free(member->heats);
    free(member->ratings);
    free(member->bounds);
    free(member->hist);
    free(member->hist_at);
    free(member->patterns);
    member->curves = member->heats = NULL;
    member->bounds = NULL;
    member->bound_count = member->bound_alloc = 0;
    member->ratings = NULL;
    member->rating_count = member->rating_alloc = 0;
    member->patterns = NULL;
    member->pattern_count = member->pattern_alloc = 0;
    member->hist = NULL;
    member->hist_at = NULL;
    member->tick_count = member->tick_alloc = 0;
    member->hist_count = member->hist_alloc = 0;
}

static void report_close(Report *report)
{
    if (!report) return;
    for (int i = 0; i < report->member_count; i++) {
        close_wav(&report->members[i]);
        free(report->members[i].pending);
        free_history(&report->members[i]);
    }
    free_history(&report->song_history);
    free(report->solo.hist);
    free(report->solo.hist_at);
    free(report->solo.hist_segment);
    free(report->group.hist);
    free(report->group.hist_at);
    free(report->group.hist_segment);
    free(report->transcript_members);
    free(report->transcript_spans);
    free(report->members);
    free(report);
}

/* The stem's name as the member's track, folded the way a folder name is. */
static void track_name(const wchar_t *file, char *out, size_t size)
{
    const wchar_t *base;
    char name[256], *dot;

    out[0] = 0;
    if (!file) return;
    base = wcsrchr(file, L'\\');
    narrow_path(base ? base + 1 : file, name, sizeof name);
    dot = strrchr(name, '.');
    if (dot) *dot = 0;
    safe_name(out, size, name);
}

/* One page per member that joins, kept for the session: a member that leaves is never
   handed the page of the member before it. */
static int add_member(Report *report, int key, const char *name)
{
    ReportMember *held;

    for (int i = 0; i < report->member_count; i++)
        if (report->members[i].key == key) return i;

    if (report->member_count == report->capacity) {
        int grown = report->capacity * 2;
        ReportMember *bigger = realloc(report->members, (size_t)grown * sizeof *bigger);
        if (!bigger) return -1;
        report->members = bigger;
        report->capacity = grown;
    }

    held = &report->members[report->member_count];
    memset(held, 0, sizeof *held);
    held->key = key;
    if (name) snprintf(held->name, sizeof held->name, "%s", name);
    else snprintf(held->name, sizeof held->name, "member %d", report->member_count + 1);
    return report->member_count++;
}

int report_own(Report *report)
{
    return report ? add_member(report, 0, "palette") : -1;
}

int report_copy(Report *report, int key, const wchar_t *sound, const wchar_t *file)
{
    char name[256], track[256];
    int member;

    if (!report || !report->stems) return -1;
    track_name(file, track, sizeof track);
    track_name(sound, name, sizeof name);

    /* One sound of the folder is one member, so the preset a take was played from
       does not name it. */
    char *preset = strstr(name, ", preset ");

    if (preset) *preset = 0;
    member = add_member(report, key, name[0] ? name : track[0] ? track : NULL);
    if (member < 0) return -1;
    if (track[0] && strcmp(track, report->members[member].track))
        snprintf(report->members[member].track, sizeof report->members[member].track, "%s", track);
    return member;
}

static signed char quantize(double value)
{
    long q = lround(value * 127.0);

    if (q < -127) q = -127;
    if (q > 127) q = 127;
    return (signed char)q;
}

/* One reading written where its take had reached, so the curves line up with the
   audio the player seeks through. */
static void tick_history(ReportMember *held, const SsReading *reading, double at)
{
    int slot = at > 0.0 ? (int)(at / 100.0) : 0;

    if (slot + 1 > held->tick_alloc) {
        int grown = held->tick_alloc ? held->tick_alloc : 512;
        signed char *curves, *heats;

        while (slot + 1 > grown) grown *= 2;
        curves = realloc(held->curves, (size_t)grown * SS_LAGS);
        if (!curves) return;
        held->curves = curves;
        heats = realloc(held->heats, (size_t)grown * SS_LAGS);
        if (!heats) return;
        held->heats = heats;
        held->tick_alloc = grown;
    }

    for (int i = held->tick_count; i < slot; i++) {
        if (held->tick_count) {
            memcpy(held->curves + (size_t)i * SS_LAGS,
                   held->curves + (size_t)(held->tick_count - 1) * SS_LAGS, SS_LAGS);
            memcpy(held->heats + (size_t)i * SS_LAGS,
                   held->heats + (size_t)(held->tick_count - 1) * SS_LAGS, SS_LAGS);
        } else {
            memset(held->curves + (size_t)i * SS_LAGS, 0, SS_LAGS);
            memset(held->heats + (size_t)i * SS_LAGS, 0, SS_LAGS);
        }
    }

    for (int k = 0; k < reading->lags && k < SS_LAGS; k++) {
        held->curves[(size_t)slot * SS_LAGS + k] = quantize(reading->curve[k]);
        held->heats[(size_t)slot * SS_LAGS + k] = quantize(reading->recent[k]);
    }
    if (slot + 1 > held->tick_count) held->tick_count = slot + 1;

    /* The module's histogram is kept once a second, for the whole take. */
    if (reading->histogram && slot / 10 != held->hist_slot) {
        held->hist_slot = slot / 10;
        if (held->hist_count == held->hist_alloc) {
            int room = held->hist_alloc ? held->hist_alloc * 2 : 256;
            unsigned short *hist = realloc(held->hist, (size_t)room * SS_LAGS * sizeof *hist);
            double *hist_at;

            if (!hist) return;
            held->hist = hist;
            hist_at = realloc(held->hist_at, (size_t)room * sizeof *hist_at);
            if (!hist_at) return;
            held->hist_at = hist_at;
            held->hist_alloc = room;
        }

        for (int i = 0; i < SS_LAGS; i++)
            held->hist[(size_t)held->hist_count * SS_LAGS + i] =
                (unsigned short)(reading->histogram[i] < 65535 ? reading->histogram[i] : 65535);
        held->hist_at[held->hist_count] = at;
        held->hist_count++;
    }
}

void report_tick(Report *report, int member, const SsReading *reading)
{
    if (!report || !reading || member < 0 || member >= report->member_count) return;
    tick_history(&report->members[member], reading, report->members[member].take_ms);
}

void report_song(Report *report, const SsReading *reading)
{
    if (!report || !report->stems || !reading) return;
    tick_history(&report->song_history, reading, report_clock(report));
}

/* A line of the one grid, and the mean peak score of the segment ending there. Both
   take the same offset onto the take's own timeline as a pattern's span does, so a
   pattern's shade begins and ends on a line. `at_ms` is the reading the line was seen
   on. */
void report_line(Report *report, int member, double at, double step, double rating,
                 double at_ms)
{
    ReportMember *held;
    double offset;

    if (!report || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    if (held->bound_count == held->bound_alloc) {
        int room = held->bound_alloc ? held->bound_alloc * 2 : 256;
        double (*bounds)[2] = realloc(held->bounds, (size_t)room * sizeof *bounds);

        if (!bounds) return;
        held->bounds = bounds;
        held->bound_alloc = room;
    }
    if (held->rating_count == held->rating_alloc) {
        int room = held->rating_alloc ? held->rating_alloc * 2 : 256;
        double (*ratings)[2] = realloc(held->ratings, (size_t)room * sizeof *ratings);

        if (!ratings) return;
        held->ratings = ratings;
        held->rating_alloc = room;
    }

    offset = held->take_ms - at_ms;
    held->bounds[held->bound_count][0] = at + offset;
    held->bounds[held->bound_count][1] = step;
    held->bound_count++;
    held->ratings[held->rating_count][0] = at + offset;
    held->ratings[held->rating_count][1] = rating;
    held->rating_count++;
    held->last_segment = step;
}

double report_rating(const Report *report, int member, double from, double to, double at_ms)
{
    const ReportMember *held;
    double offset, sum = 0.0;
    int used = 0;

    if (!report || member < 0 || member >= report->member_count || !(to > from)) return 0.0;
    held = &report->members[member];
    offset = held->take_ms - at_ms;
    for (int i = 0; i < held->mark_count; i++)
        if (held->marks[i].at >= from + offset && held->marks[i].at < to + offset) {
            sum += held->marks[i].score;
            used++;
        }
    return used ? sum / (double)used : 0.0;
}

/* A pattern the app cut on this member. Its span is session ms, so it is carried onto
   the take's own timeline: `frame` is the reading the finish was seen on, and the take
   and the module run at the same rate from the same start. */
/* Adds one span to a member's page, in milliseconds on the member's take. */
static void add_pattern(ReportMember *held, double from, double to)
{
    if (!(to > from)) return;
    if (held->pattern_count == held->pattern_alloc) {
        int room = held->pattern_alloc ? held->pattern_alloc * 2 : 8;
        double (*grown)[2] = realloc(held->patterns, (size_t)room * sizeof *grown);

        if (!grown) return;
        held->patterns = grown;
        held->pattern_alloc = room;
    }
    held->patterns[held->pattern_count][0] = from;
    held->patterns[held->pattern_count][1] = to;
    held->pattern_count++;
}

void report_pattern(Report *report, int member, double from, double to, double at_ms)
{
    ReportMember *held;
    double offset;

    if (!report || member < 0 || member >= report->member_count || !(to > from)) return;
    held = &report->members[member];
    offset = held->take_ms - at_ms;
    add_pattern(held, from + offset, to + offset);
}

void report_transcript(Report *report, const int *members, const double (*spans)[2],
                       int count, double pass_ms)
{
    if (!report) return;
    free(report->transcript_members);
    free(report->transcript_spans);
    report->transcript_members = NULL;
    report->transcript_spans = NULL;
    report->transcript_count = 0;
    report->transcript_pass = pass_ms;
    if (count <= 0 || !members || !spans || !(pass_ms > 0.0)) return;

    report->transcript_members = malloc((size_t)count * sizeof *report->transcript_members);
    report->transcript_spans = malloc((size_t)count * sizeof *report->transcript_spans);
    if (!report->transcript_members || !report->transcript_spans) {
        free(report->transcript_members);
        free(report->transcript_spans);
        report->transcript_members = NULL;
        report->transcript_spans = NULL;
        return;
    }
    memcpy(report->transcript_members, members, (size_t)count * sizeof *report->transcript_members);
    memcpy(report->transcript_spans, spans, (size_t)count * sizeof *report->transcript_spans);
    report->transcript_count = count;
}

/* Every peak is kept with the qualifiers it read and the buffer it was scored against.
   Once the list is full it keeps every other peak, so a session of any length stays
   covered. */
static void report_mark(ReportMember *member, double at, double score, int band, double peak,
                        const Qualifier *quals, int count, const double *history, int len)
{
    ReportMark *mark;

    if (!member) return;
    if (member->mark_count == REPORT_MARKS) {
        int kept = 0;

        for (int i = 0; i < member->mark_count; i++) {
            if (i % 2) {
                free(member->marks[i].quals);
                free(member->marks[i].history);
            } else member->marks[kept++] = member->marks[i];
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
        memcpy(mark->quals, quals, (size_t)count * sizeof *quals);
        mark->cap = count;
        mark->count = count;
    }
    if (history && len > 0) {
        mark->history = malloc((size_t)len * sizeof *mark->history);
        if (!mark->history) {
            free(mark->quals);
            memset(mark, 0, sizeof *mark);
            return;
        }
        for (int i = 0; i < len; i++) mark->history[i] = (float)history[i];
    }
    mark->at = at;
    mark->score = score;
    mark->band = band;
    mark->peak = peak;
    member->mark_count++;
}

/* The analyzer's flux is an average over mel bands of positive dB differences,
   so it stays inside the 80 dB floor of its spectrogram. */
#define REPORT_FLUX_SCALE 80.0

static unsigned short quantize_flux(float value)
{
    double held = value < 0.0f ? 0.0 : value > REPORT_FLUX_SCALE ? REPORT_FLUX_SCALE : value;

    return (unsigned short)lround(held * 65535.0 / REPORT_FLUX_SCALE);
}

static void record_envelopes(ReportMember *member, const ChunkAnalysisResult *chunk,
                             double at_ms)
{
    int max_slot, grown, hop = member->rate / 1000;
    double frame_ms;
    unsigned short *bigger;

    if (hop < 1) hop = 1;
    frame_ms = 1000.0 * (double)hop / (double)(member->rate > 0 ? member->rate : 1000);
    max_slot = (int)lround(at_ms - frame_ms);
    if (max_slot < 0) return;
    if (max_slot + 1 > member->envelope_alloc) {
        grown = member->envelope_alloc ? member->envelope_alloc : 1024;
        while (grown < max_slot + 1) grown *= 2;
        bigger = realloc(member->envelopes, (size_t)grown * 8 * sizeof *bigger);
        if (!bigger) return;
        memset(bigger + (size_t)member->envelope_alloc * 8, 0,
               (size_t)(grown - member->envelope_alloc) * 8 * sizeof *bigger);
        member->envelopes = bigger;
        member->envelope_alloc = grown;
    }
    if (max_slot + 1 > member->envelope_count) member->envelope_count = max_slot + 1;

    for (int i = 0; i < 100; i++) {
        int slot = (int)lround(at_ms - (100 - i) * frame_ms);
        size_t base;

        if (slot < 0) continue;
        base = (size_t)slot * 8;
        for (int b = 0; b < MAX_BANDS; b++) {
            member->envelopes[base + (size_t)b] = quantize_flux(chunk->last_flux[b][i]);
            member->envelopes[base + (size_t)MAX_BANDS + (size_t)b] =
                quantize_flux(chunk->last_dynamic_smoothing[b][i]);
        }
    }
}

/* A peak's qualifier times are lags behind its own end, which is on the analyzer's
   clock; the take starts `offset` into that clock, so they land on the member's own
   recording whether the analyzer has had to skip or not. */
void report_chunk(Report *report, int member, const ChunkAnalysisResult *chunk, double end_ms,
                  double at_ms)
{
    ReportMember *held;
    double offset;

    if (!report || !chunk || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    offset = at_ms - end_ms;
    report->tolerance = chunk->tolerance;
    record_envelopes(held, chunk, at_ms);

    for (int p = 0; p < chunk->peak_list.num_peaks; p++) {
        const PeakResult *peak = &chunk->peak_list.peaks[p];
        double at = peak->time * 1000.0 + offset;

        if (!report->score_seen) {
            report->score_seen = 1;
            report->score_min = report->score_max = peak->total_score;
        }
        if (peak->total_score < report->score_min) report->score_min = peak->total_score;
        if (peak->total_score > report->score_max) report->score_max = peak->total_score;
        report_mark(held, at, peak->total_score, peak->band_idx, peak->peak_val,
                    peak->qualifiers, peak->num_qualifiers, peak->snapshot, REPORT_LEN);
    }
}

static void history_hist(ReportHistory *held, const int *histogram, int len, double segment,
                         double at_ms)
{
    if (!histogram || len <= 0) return;
    if (held->hist_len && held->hist_len != len) return;
    if (!held->hist_step) held->hist_step = 1000.0;
    if (held->hist_count && at_ms - held->hist_at[held->hist_count - 1] < held->hist_step - 1.0)
        return;
    if (held->hist_count == held->hist_alloc) {
        int room = held->hist_alloc ? held->hist_alloc * 2 : 64;

        if (room > 300) room = 300;
        if (room == held->hist_alloc) {
            int kept = 0;

            for (int i = 0; i < held->hist_count; i += 2) {
                memmove(held->hist + (size_t)kept * len, held->hist + (size_t)i * len,
                        (size_t)len * sizeof *held->hist);
                held->hist_at[kept] = held->hist_at[i];
                held->hist_segment[kept++] = held->hist_segment[i];
            }
            held->hist_count = kept;
            held->hist_step *= 2.0;
            return;
        }
        {
            unsigned short *hist = realloc(held->hist, (size_t)room * len * sizeof *hist);
            double *at, *segment_at;

            if (!hist) return;
            held->hist = hist;
            at = realloc(held->hist_at, (size_t)room * sizeof *at);
            if (!at) return;
            held->hist_at = at;
            segment_at = realloc(held->hist_segment, (size_t)room * sizeof *segment_at);
            if (!segment_at) return;
            held->hist_segment = segment_at;
            held->hist_alloc = room;
        }
    }
    for (int i = 0; i < len; i++)
        held->hist[(size_t)held->hist_count * len + i] =
            (unsigned short)(histogram[i] < 0 ? 0 : histogram[i] > 65535 ? 65535 : histogram[i]);
    held->hist_at[held->hist_count] = at_ms;
    held->hist_segment[held->hist_count] = segment;
    held->hist_count++;
    held->hist_len = len;
}

void report_hist(Report *report, int which, const int *histogram, int len, double segment,
                 double at_ms)
{
    if (!report) return;
    history_hist(which == REPORT_SOLO ? &report->solo : &report->group, histogram, len, segment,
                 at_ms);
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

double report_taken(const Report *report, int member)
{
    if (!report || member < 0 || member >= report->member_count) return 0.0;
    return report->members[member].take_ms;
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

/* The take's own envelope: a min/max pair every two milliseconds, capped so a long
   session stays a file the page can hold. A pair covers its share of the take rather
   than a whole number of samples, so the pairs reach the take's end and the page draws
   each sound where it is heard; a whole number left the tail out and stretched the wave. */
static int read_envelope(const char *path, int rate, double **lows, double **highs)
{
    FILE *file = open_file(path, "rb");
    long size, count, buckets, used = 0;
    short low = 32767, high = -32768;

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
    if (buckets > count) buckets = count;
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
    for (long i = 0; i < count; i++) {
        short sample;
        long bucket = (long)((long long)i * buckets / count);

        if (fread(&sample, 2, 1, file) != 1) break;
        while (used < bucket) {
            (*lows)[used] = round(low / 32768.0 * 10000.0) / 10000.0;
            (*highs)[used] = round(high / 32768.0 * 10000.0) / 10000.0;
            used++;
            low = 32767;
            high = -32768;
        }
        if (sample < low) low = sample;
        if (sample > high) high = sample;
    }
    if (used < buckets) {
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

/* A session's history runs to megabytes, and a character at a time is what kept a
   report from finishing inside the seconds a console close leaves, so the characters
   are gathered into whole lines before they are written. */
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

/* The histories and the self-similarity over the session, in one file: the page reads
   each of them at the playhead. A stems report writes the group's once, and every
   member folder loads that one file. */
static void write_history(FILE *file, const char *name, const ReportHistory *held)
{
    const void *array;
    int count;

    fprintf(file, "\"%s\":{\"hist_len\":%d,\"hist\":\"", name, held->hist_len);
    if (held->hist_count > 0) {
        array = held->hist;
        count = held->hist_count * held->hist_len;
        write_base64(file, &array, &count, 1, sizeof *held->hist);
    }
    fprintf(file, "\",\"hist_times\":[");
    for (int i = 0; i < held->hist_count; i++) {
        if (i) fputc(',', file);
        write_number(file, held->hist_at[i]);
    }
    fprintf(file, "],\"hist_segment\":[");
    for (int i = 0; i < held->hist_count; i++) {
        if (i) fputc(',', file);
        write_number(file, held->hist_segment[i]);
    }
    fprintf(file, "]}");
}

static int write_buffers(const char *folder, const Report *report, const ReportMember *member)
{
    char path[1500], part[1520];
    FILE *file;
    const void *array;
    int count, curve_bytes = member->tick_count * SS_LAGS;

    snprintf(path, sizeof path, "%s/buffers.js", folder);
    file = open_part(path, part, sizeof part);
    if (!file) {
        log_error("Could not write '%s'.\n", path);
        return 0;
    }

    fprintf(file, "window.reportBuffers={");
    if (report->solo.hist_len) {
        write_history(file, "solo", &report->solo);
        fputc(',', file);
    }
    write_history(file, "group", &report->group);
    fputc(',', file);

    fprintf(file, "\"lags\":%d,\"frame_ms\":%.6f,\"times\":[", SS_LAGS, SS_FRAME_MS);
    for (int i = 0; i < member->hist_count; i++) {
        if (i) fputc(',', file);
        write_number(file, member->hist_at[i]);
    }
    fprintf(file, "],\"ref_hist\":\"");
    count = member->hist_count * SS_LAGS;
    if (count > 0) {
        array = member->hist;
        write_base64(file, &array, &count, 1, sizeof *member->hist);
    }
    fprintf(file, "\",\"curve\":\"");
    if (curve_bytes > 0) {
        array = member->curves;
        count = curve_bytes;
        write_base64(file, &array, &count, 1, 1);
    }
    fprintf(file, "\",\"heat\":\"");
    if (curve_bytes > 0) {
        array = member->heats;
        count = curve_bytes;
        write_base64(file, &array, &count, 1, 1);
    }
    fprintf(file, "\"};");

    if (!close_part(file, part, path)) {
        log_error("Could not write '%s'.\n", path);
        return 0;
    }
    return 1;
}

/* The member's peaks and the qualifiers they read, on the take's own timeline, and the
   one history they all read: each peak says where its window starts in it. */
static int write_peaks(const char *folder, const Report *report, const ReportMember *member)
{
    char path[1500], part[1520];
    FILE *file;
    const void *array;
    int count;

    snprintf(path, sizeof path, "%s/peaks.js", folder);
    file = open_part(path, part, sizeof part);
    if (!file) {
        log_error("Could not write '%s'.\n", path);
        return 0;
    }
    fprintf(file, "window.reportPeaks={\"len\":%d,\"tolerance_ms\":%.4f,\"score_min\":%.6f,"
                  "\"score_max\":%.6f,\"flux_scale\":%.1f,\"times\":[", REPORT_LEN,
            report->tolerance, report->score_min, report->score_max, REPORT_FLUX_SCALE);
    for (int i = 0; i < member->mark_count; i++) {
        if (i) fputc(',', file);
        write_number(file, member->marks[i].at);
    }
    fprintf(file, "],\"scores\":[");
    for (int i = 0; i < member->mark_count; i++) {
        if (i) fputc(',', file);
        write_number(file, member->marks[i].score);
    }
    fprintf(file, "],\"values\":[");
    for (int i = 0; i < member->mark_count; i++) {
        if (i) fputc(',', file);
        write_number(file, member->marks[i].peak);
    }
    fprintf(file, "],\"bands\":[");
    for (int i = 0; i < member->mark_count; i++) {
        if (i) fputc(',', file);
        fprintf(file, "%d", member->marks[i].band);
    }
    fprintf(file, "],\"quals\":[");
    for (int i = 0; i < member->mark_count; i++) {
        const ReportMark *mark = &member->marks[i];

        if (i) fputc(',', file);
        fputc('[', file);
        for (int q = 0; q < mark->count; q++)
            fprintf(file, "%s[%.4f,%.4f,%.4f]", q ? "," : "", mark->quals[q].ms,
                    mark->quals[q].orig_ms, mark->quals[q].val);
        fputc(']', file);
    }
    fprintf(file, "],\"history\":\"");
    if (member->mark_count) {
        const void **buffers = malloc((size_t)member->mark_count * sizeof *buffers);
        int *lens = malloc((size_t)member->mark_count * sizeof *lens);

        if (buffers && lens) {
            for (int i = 0; i < member->mark_count; i++) {
                buffers[i] = member->marks[i].history;
                lens[i] = REPORT_LEN;
            }
            write_base64(file, buffers, lens, member->mark_count, sizeof(float));
        }
        free(buffers);
        free(lens);
    }
    fprintf(file, "\",\"envelopes\":\"");
    if (member->envelope_count > 0) {
        array = member->envelopes;
        count = member->envelope_count * 8;
        write_base64(file, &array, &count, 1, sizeof(unsigned short));
    }
    fprintf(file, "\"};");
    if (!close_part(file, part, path)) {
        log_error("Could not write '%s'.\n", path);
        return 0;
    }
    return 1;
}

static int write_member(Report *report, ReportMember *member)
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
    if (report->stems) {
        snprintf(path, sizeof path, "%s/buffers.js", folder);
        file = open_part(path, part, sizeof part);
        if (file) {
            fputs("document.write('<script src=\"../buffers.js\"><\\/script>');", file);
            if (!close_part(file, part, path)) {
                log_error("Could not write '%s'.\n", path);
                ok = 0;
            }
        } else {
            log_error("Could not write '%s'.\n", path);
            ok = 0;
        }
    } else if (!write_buffers(folder, report, member)) ok = 0;
    if (!write_peaks(folder, report, member)) ok = 0;

    snprintf(path, sizeof path, "%s/report_data.js", folder);
    file = open_part(path, part, sizeof part);
    if (!file) {
        log_error("Could not write '%s'.\n", path);
        free(lows);
        free(highs);
        return 0;
    }
    fprintf(file, "window.reportData={\"title\":\"%s\",\"member\":\"%s\",\"track\":\"%s\","
                  "\"instance\":\"%s\",\"stems\":%d,\"total_dur_s\":",
            member->track[0] ? member->track : member->name, member->name, member->track,
            report->instance, report->stems);
    write_number(file, member->take_ms > 0.0 ? member->take_ms / 1000.0 : report_clock(report) / 1000.0);
    int rate = member->rate ? member->rate : report->rate;

    fprintf(file, ",\"timeline_step_ms\":100,\"sample_rate\":%d", rate);
    fprintf(file, ",\"lags\":%d,\"frame_ms\":%.6f,\"lag_from_ms\":%.6f",
            SS_LAGS, SS_FRAME_MS, SS_LO * SS_FRAME_MS);
    fprintf(file, ",\"segment_ms\":%.4f,\"segment_source\":\"%s\",\"tolerance_ms\":%.4f,"
                  "\"audio\":\"%s\"", member->last_segment,
            report->stems ? "group" : "solo", report->tolerance,
            member->take[0] ? "recording.wav" : "");
    fprintf(file, ",\"waveform_min\":[");
    for (int i = 0; i < points; i++) fprintf(file, i ? ",%.4f" : "%.4f", lows[i]);
    fprintf(file, "],\"waveform_max\":[");
    for (int i = 0; i < points; i++) fprintf(file, i ? ",%.4f" : "%.4f", highs[i]);
    fprintf(file, "],\"rating\":[");
    for (int i = 0; i < member->rating_count; i++) {
        if (i) fputc(',', file);
        fputc('[', file);
        write_number(file, member->ratings[i][0]);
        fputc(',', file);
        write_number(file, member->ratings[i][1]);
        fputc(']', file);
    }
    fprintf(file, "],\"bounds\":[");
    for (int i = 0; i < member->bound_count; i++) {
        fprintf(file, "%s[", i ? "," : "");
        write_number(file, member->bounds[i][0]);
        fputc(',', file);
        write_number(file, member->bounds[i][1]);
        fputc(']', file);
    }
    fprintf(file, "],\"patterns\":[");
    for (int i = 0; i < member->pattern_count; i++)
        fprintf(file, "%s{\"from_ms\":%.1f,\"to_ms\":%.1f}", i ? "," : "",
                member->patterns[i][0], member->patterns[i][1]);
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

static int append_link(char **links, size_t *length, size_t *size, const char *entry)
{
    size_t need = strlen(entry);

    if (*length + need + 1 > *size) {
        size_t grown = *size ? *size : 4096;
        char *bigger;

        while (grown < *length + need + 1) grown *= 2;
        bigger = realloc(*links, grown);
        if (!bigger) return 0;
        *links = bigger;
        *size = grown;
    }
    memcpy(*links + *length, entry, need + 1);
    *length += need;
    return 1;
}

static void write_index(Report *report)
{
    char path[1500], part[1520], lines[512], *links = NULL;
    size_t length = 0, size = 0;

    snprintf(lines, sizeof lines, "<p>Instance: %s</p><p>Duration: %.2fs</p>",
             report->kind, report_clock(report) / 1000.0);
    for (int i = 0; i < report->member_count; i++) {
        ReportMember *member = &report->members[i];
        char entry[860];

        if (member->track[0] && strcmp(member->track, member->name))
            snprintf(entry, sizeof entry, "<li><a href=\"%s/report.html\">%s</a> — %s</li>",
                     member->name, member->name, member->track);
        else
            snprintf(entry, sizeof entry, "<li><a href=\"%s/report.html\">%s</a></li>",
                     member->name, member->name);
        if (!append_link(&links, &length, &size, entry)) break;
    }
    snprintf(path, sizeof path, "%s/index.html", report->folder);
    FILE *    file = open_part(path, part, sizeof part);
    if (!file) {
        log_error("Could not write '%s'.\n", path);
        free(links);
        return;
    }
    fprintf(file, INDEX_PAGE, lines, links ? links : "");
    free(links);
    if (!close_part(file, part, path)) log_error("Could not write '%s'.\n", path);
}

/* Every member's page is its own files, so they can go down at once: a session's
   curves run to megabytes and a console close leaves a few seconds for all of it. */
typedef struct {
    Report *report;
} ReportPass;

static volatile LONG passNext;
static ReportPass pass;

static DWORD WINAPI pass_worker(void *unused)
{
    Report *report = pass.report;

    (void)unused;
    for (;;) {
        int i = (int)InterlockedIncrement(&passNext);

        if (i >= report->member_count) break;
        write_member(report, &report->members[i]);
        free_history(&report->members[i]);
    }
    return 0;
}

static void write_all(Report *report)
{
    HANDLE *threads = malloc((size_t)report->member_count * sizeof *threads);
    SYSTEM_INFO info;
    int started = 0, want;

    /* The index is the smallest part and names every member, so it goes down before the
       pages: a report that is cut short still has a page to open. The song's one copy
       of the curves and the histogram goes down before the pages that read it too. */
    write_index(report);
    if (report->stems) {
        write_buffers(report->folder, report, &report->song_history);
        free_history(&report->song_history);
    }
    pass.report = report;
    passNext = -1;

    GetSystemInfo(&info);
    want = (int)info.dwNumberOfProcessors - 1;
    if (want > report->member_count) want = report->member_count;
    if (want < 0) want = 0;
    if (!threads) want = 0;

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
    free(threads);
}

/* The transcript's patterns repeat on every pass of the stems pages' takes. */
static void transcript_patterns(Report *report)
{
    if (!report || !report->stems || !report->transcript_count || !(report->transcript_pass > 0.0))
        return;

    for (int i = 0; i < report->transcript_count; i++) {
        int member = report->transcript_members[i];
        double from = report->transcript_spans[i][0];
        double to = report->transcript_spans[i][1];
        ReportMember *held;
        double total;

        if (member < 0 || member >= report->member_count) continue;
        held = &report->members[member];
        total = held->take_ms;
        if (!(total > 0.0)) total = report_clock(report);
        for (double base = 0.0; base < total; base += report->transcript_pass) {
            double start = base + from, end = base + to;

            if (start < 0.0) start = 0.0;
            if (end > total) end = total;
            add_pattern(held, start, end);
        }
    }
}

int report_finish(Report *report)
{
    if (!report) return -1;
    /* A session that never played a song still gets its report, beside the program. */
    use_folder(report, NULL);
    for (int i = 0; i < report->member_count; i++) close_wav(&report->members[i]);
    transcript_patterns(report);
    /* The log is the other small part, so it is copied before the members are written. */
    copy_log();
    write_all(report);
    if (report->song[0]) stamp_folder(report->root);
    report_close(report);
    return 0;
}
