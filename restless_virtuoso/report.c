/* See report.h. Every peak and every history sample kept here is the reading the
   member's own analyzer gave at the tick it was played. Nothing is recomputed. */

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
void log_trace(const char *format, ...);
void stamp_folder(const wchar_t *folder);

#define WAV_HEADER 44

typedef struct {
    double at, score, peak, segment_ms, tolerance_ms;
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
    /* The self-similarity curve at every 100 ms of the take, for its solo lag curve:
       one byte a lag, so a long session still writes a report a page can hold. */
    signed char *curves;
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
    /* The loop points of the pass, on the take's own timeline. */
    double *loops;
    int loop_count, loop_alloc, loop_streamed;
    /* The segment lengths the report waits to state: start, end and length. */
    double (*pending_seg)[3];
    int pending_seg_count, pending_seg_alloc, pending_seg_streamed;
    double pending_until, pending_step;
    double last_segment;    /* the segment in play at the take's end, ms */
    double history_start;   /* the shared history clock at the take's start, ms */
    /* The app's patterns on this take, on the take's own timeline. */
    double (*patterns)[2];
    int pattern_count, pattern_alloc;
    /* The member's own accumulated flux history, streamed to its history.js. */
    ReportHistory history;
    FILE *history_file;
    char history_path[1500], history_part[1520];
    int history_open, history_streamed;
    int tick_count, tick_alloc, hist_slot;
    /* The member's self-similarity histogram once a second, as the module counts it. */
    unsigned short *hist;
    double *hist_at;
    int hist_count, hist_alloc;
    /* The running files: data is appended as it is generated, so closing only
       finishes the tails and renames the files into place. The peaks are split into
       parts no browser script string can be too long for. */
    FILE *peaks_file, *phist_file, *data_file, *buffers_file;
    char peaks_path[1500], peaks_part[1520];
    char phist_path[1500], phist_part[1520];
    int peaks_parts, phist_parts;
    char data_path[1500], data_part[1520];
    char buffers_path[1500], buffers_part[1520];
    int streams_open;
    int marks_streamed, env_streamed, line_streamed;
    int curve_streamed, hist_streamed;
    long long wf_index, wf_bucket;
    int wf_low, wf_high, wf_has;
    float wf_min_buf[512], wf_max_buf[512];
    int wf_pending;
    FILE *env_file, *curve_file;
    char env_path[1500], env_part_path[1520];
    char curve_path[1500], curve_part_path[1520];
    int env_part, curve_part;
} ReportMember;

struct Report {
    char folder[1024], session[1024], own_name[256], kind[32], instance[256];
    char title[512];
    wchar_t song[1024], root[1024];
    SYSTEMTIME started;
    ULONGLONG opened;
    int rate, stems, capacity, member_count;
    int flat, start_set;
    double start_ms, hard_tolerance;
    ReportMember *members;
    ReportMember song_history;  /* the group song's self-similarity, for stems */
    double tolerance;
    int score_seen;
    double score_min, score_max;
};

static void open_member_streams(Report *report, ReportMember *member);
static void open_peaks_part(Report *report, ReportMember *member, int header);
static void write_base64(FILE *file, const void *const *buffers, const int *lens, int count,
                         size_t width);
static void stream_peaks(Report *report, ReportMember *member);
static void stream_envelopes(Report *report, ReportMember *member);
static void stream_lines(Report *report, ReportMember *member);
static void stream_loops(Report *report, ReportMember *member);
static void stream_pending(Report *report, ReportMember *member);
static void stream_buffers(Report *report, ReportMember *member, int final);
static void stream_pattern_change(Report *report, ReportMember *member, int old_count,
                                  double old_to);
static void ensure_history_stream(Report *report, ReportMember *member);
static void rewrite_history_stream(Report *report, ReportMember *member);
static void append_history_stream(Report *report, ReportMember *member);
static void finalize_member(Report *report, ReportMember *member, int rate);
static void finalize_report_files(Report *report);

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

/* Copies a tool from beside the running executable, or from the folder above it,
   beside the report's index.html. */
static void copy_tool(Report *report, const char *name)
{
    wchar_t module[1100], source[1200], target[2200], wide_name[128], *slash;
    char path[1600];

    if (!report || !report->session[0] || !GetModuleFileNameW(NULL, module, 1099)) return;
    if (!(slash = wcsrchr(module, L'\\'))) return;
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, wide_name, 127) <= 0) return;
    slash[1] = 0;
    swprintf(source, 1200, L"%ls%ls", module, wide_name);
    if (GetFileAttributesW(source) == INVALID_FILE_ATTRIBUTES) {
        slash[0] = 0;
        if (!(slash = wcsrchr(module, L'\\'))) return;
        slash[1] = 0;
        swprintf(source, 1200, L"%ls%ls", module, wide_name);
    }
    snprintf(path, sizeof path, "%s/%s", report->session, name);
    wide_path(path, target, 2200, 1);
    if (!target[0] || !CopyFileW(source, target, FALSE))
        log_error("Could not copy '%ls' to '%s'.\n", source, path);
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

/* An instrument's one member is its report folder itself; a stems member has a
   folder of its own beside the shared history and buffers. */
static void member_dir(const Report *report, const ReportMember *member, char *out, size_t size)
{
    if (report->stems && !report->flat) snprintf(out, size, "%s/%s", report->folder, member->name);
    else snprintf(out, size, "%s", report->folder);
}

static int is_song_history(const Report *report, const ReportMember *member)
{
    return report->stems && !report->flat && member == &report->song_history;
}

static const char *buffers_global(const Report *report, const ReportMember *member)
{
    return is_song_history(report, member) ? "reportSongBuffers" : "reportBuffers";
}

static const char *curve_global(const Report *report, const ReportMember *member)
{
    return is_song_history(report, member) ? "reportSongCurve" : "reportCurve";
}

static void stream_folder(const Report *report, const ReportMember *member, char *out, size_t size)
{
    if (is_song_history(report, member)) snprintf(out, size, "%s", report->folder);
    else member_dir(report, member, out, size);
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

static Report *report_new(const char *kind, const char *instance, const char *name,
                          int members, int rate, const SYSTEMTIME *started)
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
    snprintf(report->own_name, sizeof report->own_name, "%s",
             name && name[0] ? name : "instrument");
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

/* The folder one run shares, so instances started together on the same song write into
   the folder of the first report opened. The section goes away when the last instance
   closes, so a later run makes a folder of its own. */
typedef struct {
    volatile LONG lock, count;
    wchar_t root[8][1024], session[8][1300];
} ReportSessions;

static HANDLE sessionMapping;
static ReportSessions *sessions;

static void shared_session(const wchar_t *root, const wchar_t *candidate, wchar_t *out,
                           size_t size)
{
    if (!sessionMapping) {
        sessionMapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                            sizeof(ReportSessions), "Local\\RestlessVirtuosoReports");
        sessions = sessionMapping ? MapViewOfFile(sessionMapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                                  sizeof(ReportSessions)) : NULL;
    }
    if (!sessions) {
        wcsncpy(out, candidate, size - 1);
        out[size - 1] = 0;
        return;
    }

    while (InterlockedCompareExchange(&sessions->lock, 1, 0)) Sleep(0);
    int slot = -1, used = (int)sessions->count;
    if (used > 8) used = 8;
    for (int i = 0; i < used; i++)
        if (!_wcsicmp(sessions->root[i], root)) {
            wcsncpy(out, sessions->session[i], size - 1);
            out[size - 1] = 0;
            InterlockedExchange(&sessions->lock, 0);
            return;
        }
    slot = (int)sessions->count % 8;
    InterlockedIncrement(&sessions->count);
    wcsncpy(sessions->root[slot], root, 1023);
    sessions->root[slot][1023] = 0;
    wcsncpy(sessions->session[slot], candidate, 1299);
    sessions->session[slot][1299] = 0;
    wcsncpy(out, candidate, size - 1);
    out[size - 1] = 0;
    InterlockedExchange(&sessions->lock, 0);
}

/* The session's folder, made the first time the song it belongs to is known: `base`
   is that song's [stems] or [palettes] folder, and nothing for the program's own
   folder. It is named by the date and time the first report of the run was opened, so
   instances running together share it and a report made from an older song still gets
   a folder of its own. Every take held until then is written out as it lands. */
static void use_folder(Report *report, const wchar_t *base)
{
    wchar_t root[1024] = L"", session[1300], *last;
    char narrow[2048], name[256];
    size_t length;
    SYSTEMTIME stamp;

    if (!report || report->folder[0]) return;
    if (base && base[0]) song_root(base, root, 1024);
    else if (GetModuleFileNameW(NULL, root, 1023) && (last = wcsrchr(root, L'\\'))) *last = 0;

    length = wcslen(root);
    const wchar_t *sep = length && (root[length - 1] == L'\\' || root[length - 1] == L'/') ? L"" : L"\\";
    stamp = report->started;
    if (base && base[0]) {
        wchar_t candidate[1300], held[1300];

        swprintf(candidate, 1300, L"%ls%ls[reports]\\%04d-%02d-%02d-%02d-%02d-%02d", root, sep,
                 stamp.wYear, stamp.wMonth, stamp.wDay, stamp.wHour, stamp.wMinute,
                 stamp.wSecond);
        shared_session(root, candidate, held, 1300);
        wcscpy(session, held);
    } else {
        swprintf(session, 1300, L"%ls%ls[reports]\\%04d-%02d-%02d-%02d-%02d-%02d_%ls_%lu",
                 root, sep, stamp.wYear, stamp.wMonth, stamp.wDay,
                 stamp.wHour, stamp.wMinute, stamp.wSecond,
                 report->stems ? L"stems" : L"instrument",
                 (unsigned long)GetCurrentProcessId());
    }
    narrow_path(session, narrow, sizeof narrow);
    snprintf(report->session, sizeof report->session, "%s", narrow);
    make_dirs(report->session);
    if (base && base[0]) {
        safe_name(name, sizeof name, report->stems ? "stems" : report->own_name[0] ? report->own_name : "instrument");
        for (int attempt = 1; attempt < 100 && !report->folder[0]; attempt++) {
            char dir[1600], suffix[16] = "";

            if (attempt > 1) snprintf(suffix, sizeof suffix, "-%d", attempt);
            snprintf(dir, sizeof dir, "%s/%s%s", report->session, name, suffix);
            if (make_dir(dir) == 0) snprintf(report->folder, sizeof report->folder, "%s", dir);
        }
        if (!report->folder[0])
            snprintf(report->folder, sizeof report->folder, "%s/%s", report->session, name);
    } else snprintf(report->folder, sizeof report->folder, "%s", report->session);
    wcscpy(report->root, root);
    snprintf(copy_log_to, sizeof copy_log_to, "%s", report->session);
    if (!copy_log_armed) atexit(copy_log);
    copy_log_armed = 1;

    if (report->stems) stream_buffers(report, &report->song_history, 0);
    for (int i = 0; i < report->member_count; i++) open_member_streams(report, &report->members[i]);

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
static Report *open_session(int stems, int members, int rate, const char *name)
{
    SYSTEMTIME now;
    char instance[256];
    Report *report;

    GetLocalTime(&now);
    snprintf(instance, sizeof instance, "%s instance %lu, %04d-%02d-%02d %02d:%02d:%02d",
             stems ? "stems" : "instrument", (unsigned long)GetCurrentProcessId(),
             now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    report = report_new(stems ? "stems" : "instrument", instance, name, members, rate, &now);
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
                       int members, int rate, const char *name)
{
    if (!report) {
        if (rate <= 0) return NULL;
        report = open_session(stems, members, rate, name);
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
            report = open_session(stems, members, rate, name);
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
    free(member->ratings);
    free(member->bounds);
    free(member->loops);
    free(member->pending_seg);
    free(member->hist);
    free(member->hist_at);
    free(member->patterns);
    member->curves = NULL;
    member->bounds = NULL;
    member->bound_count = member->bound_alloc = 0;
    member->ratings = NULL;
    member->rating_count = member->rating_alloc = 0;
    member->loops = NULL;
    member->loop_count = member->loop_alloc = member->loop_streamed = 0;
    member->pending_seg = NULL;
    member->pending_seg_count = member->pending_seg_alloc = member->pending_seg_streamed = 0;
    member->pending_until = member->pending_step = 0.0;
    member->patterns = NULL;
    member->pattern_count = member->pattern_alloc = 0;
    free(member->history.hist);
    free(member->history.hist_at);
    free(member->history.hist_segment);
    memset(&member->history, 0, sizeof member->history);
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
    {
        int index = report->member_count++;

        if (report->folder[0]) open_member_streams(report, &report->members[index]);
        return index;
    }
}

int report_own(Report *report)
{
    return report ? add_member(report, 0, report->own_name[0] ? report->own_name : "instrument") : -1;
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

Report *report_replay(const char *folder, const char *instance, const char *member,
                      const char *track, const char *title, int stems, int rate,
                      double start_ms, double tolerance_ms)
{
    SYSTEMTIME now;

    if (!folder || !folder[0] || rate <= 0) return NULL;
    GetLocalTime(&now);
    Report *report = report_new("replay", instance, member, 1, rate, &now);
    if (!report) return NULL;
    report->stems = stems;
    report->flat = 1;
    report->start_set = 1;
    report->start_ms = start_ms;
    report->hard_tolerance = tolerance_ms;
    snprintf(report->title, sizeof report->title, "%s", title ? title : "");
    snprintf(report->session, sizeof report->session, "%s", folder);
    snprintf(report->folder, sizeof report->folder, "%s", folder);
    report->opened = GetTickCount64();
    make_dirs(report->folder);
    int index = add_member(report, 0, member && member[0] ? member : "instrument");
    if (index < 0) {
        report_close(report);
        return NULL;
    }
    if (track && track[0])
        snprintf(report->members[index].track, sizeof report->members[index].track, "%s", track);
    return report;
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
static void tick_history(Report *report, ReportMember *held, const SsReading *reading, double at)
{
    int slot = at > 0.0 ? (int)(at / 100.0) : 0;

    if (slot + 1 > held->tick_alloc) {
        int grown = held->tick_alloc ? held->tick_alloc : 512;
        signed char *curves;

        while (slot + 1 > grown) grown *= 2;
        curves = realloc(held->curves, (size_t)grown * SS_LAGS);
        if (!curves) return;
        held->curves = curves;
        held->tick_alloc = grown;
    }

    for (int i = held->tick_count; i < slot; i++) {
        if (held->tick_count) {
            memcpy(held->curves + (size_t)i * SS_LAGS,
                   held->curves + (size_t)(held->tick_count - 1) * SS_LAGS, SS_LAGS);
        } else {
            memset(held->curves + (size_t)i * SS_LAGS, 0, SS_LAGS);
        }
    }

    for (int k = 0; k < reading->lags && k < SS_LAGS; k++) {
        held->curves[(size_t)slot * SS_LAGS + k] = quantize(reading->curve[k]);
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
    stream_buffers(report, held, 0);
}

void report_tick(Report *report, int member, const SsReading *reading)
{
    if (!report || !reading || member < 0 || member >= report->member_count) return;
    tick_history(report, &report->members[member], reading, report->members[member].take_ms);
}

void report_song(Report *report, const SsReading *reading, double at_ms)
{
    if (!report || !report->stems || !reading) return;
    tick_history(report, &report->song_history, reading, at_ms > 0.0 ? at_ms : report_clock(report));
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
    held->history_start = -offset;
    held->bounds[held->bound_count][0] = at + offset;
    held->bounds[held->bound_count][1] = step;
    held->bound_count++;
    held->ratings[held->rating_count][0] = at + offset;
    held->ratings[held->rating_count][1] = rating;
    held->rating_count++;
    held->last_segment = step;
    stream_lines(report, held);
}

static int append_pending(ReportMember *held, double start, double end, double step)
{
    int last;

    if (held->pending_seg_count == held->pending_seg_alloc) {
        int room = held->pending_seg_alloc ? held->pending_seg_alloc * 2 : 32;
        double (*grown)[3] = realloc(held->pending_seg, (size_t)room * sizeof *grown);

        if (!grown) return 0;
        held->pending_seg = grown;
        held->pending_seg_alloc = room;
    }
    last = held->pending_seg_count++;
    held->pending_seg[last][0] = start;
    held->pending_seg[last][1] = end;
    held->pending_seg[last][2] = step;
    return 1;
}

void report_pending(Report *report, int member, double until, double step, double at_ms)
{
    ReportMember *held;
    double to;
    int last;

    if (!report || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    last = held->pending_seg_count - 1;
    if (!(until > 0.0) || !(step > 0.0) ||
        llround(step) == llround(held->last_segment)) {
        if (!(held->pending_until > 0.0)) return;
        /* The report states the segment now, or the momentary one went back to it. */
        if (last >= 0 && held->take_ms < held->pending_seg[last][1]) {
            held->pending_seg[last][1] = held->take_ms > held->pending_seg[last][0]
                ? held->take_ms : held->pending_seg[last][0];
            if (held->pending_seg_streamed > last) held->pending_seg_streamed = last;
            stream_pending(report, held);
        }
        held->pending_until = held->pending_step = 0.0;
        return;
    }
    to = until + held->take_ms - at_ms;
    if (held->pending_until > 0.0 && llround(step) == llround(held->pending_step)) {
        if (fabs(until - held->pending_until) < 0.5 && fabs(step - held->pending_step) < 0.5)
            return;
        if (last >= 0) {
            held->pending_seg[last][1] = to;
            held->pending_seg[last][2] = step;
        }
    } else {
        int rewrite = held->pending_until > 0.0 && last >= 0;

        if (rewrite)
            held->pending_seg[last][1] = held->take_ms > held->pending_seg[last][0]
                ? held->take_ms : held->pending_seg[last][0];
        if (!append_pending(held, held->take_ms, to, step)) return;
        if (rewrite && held->pending_seg_streamed > last) held->pending_seg_streamed = last;
        last = held->pending_seg_count - 1;
    }
    held->pending_until = until;
    held->pending_step = step;
    if (held->pending_seg_streamed > last) held->pending_seg_streamed = last;
    stream_pending(report, held);
}

void report_loop(Report *report, int member, double at, double at_ms)
{
    ReportMember *held;

    if (!report || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    if (held->loop_count == held->loop_alloc) {
        int room = held->loop_alloc ? held->loop_alloc * 2 : 16;
        double *grown = realloc(held->loops, (size_t)room * sizeof *grown);

        if (!grown) return;
        held->loops = grown;
        held->loop_alloc = room;
    }
    held->loops[held->loop_count++] = at + held->take_ms - at_ms;
    stream_loops(report, held);
}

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

/* A pattern the app cut on this member. Its span is session ms, so it is carried onto
   the take's own timeline: `at_ms` is the reading the finish was seen on, and the take
   and the module run at the same rate from the same start. */
void report_pattern(Report *report, int member, double from, double to, double at_ms)
{
    ReportMember *held;
    double offset;
    int old_count;
    double old_to;

    if (!report || member < 0 || member >= report->member_count || !(to > from)) return;
    held = &report->members[member];
    offset = held->take_ms - at_ms;
    old_count = held->pattern_count;
    old_to = old_count ? held->patterns[old_count - 1][1] : 0.0;
    add_pattern(held, from + offset, to + offset);
    stream_pattern_change(report, held, old_count, old_to);
}

/* Every peak is kept with the qualifiers it read and the buffer it was scored against. */
static void report_mark(ReportMember *member, double at, double score, int band, double peak,
                        double segment_ms, double tolerance_ms, const Qualifier *quals, int count,
                        const double *history, int len)
{
    ReportMark *mark;

    if (!member) return;
    if (member->mark_count == member->mark_alloc) {
        int grown = member->mark_alloc ? member->mark_alloc * 2 : 256;
        ReportMark *bigger;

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
    mark->segment_ms = segment_ms;
    mark->tolerance_ms = tolerance_ms;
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
    double offset, qual_tolerance = 0.0;
    int hop;

    if (!report || !chunk || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    offset = at_ms - end_ms;
    report->tolerance = chunk->tolerance;
    record_envelopes(held, chunk, at_ms);
    stream_envelopes(report, held);
    hop = held->rate / 1000;
    if (hop < 1) hop = 1;
    if (held->rate > 0) {
        double frame_ms = 1000.0 * (double)hop / (double)held->rate;
        qual_tolerance = (double)lround(chunk->tolerance / frame_ms) * frame_ms;
    }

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
                    chunk->metrics.lag_histogram_ms, qual_tolerance,
                    peak->qualifiers, peak->num_qualifiers,
                    peak->snapshot, REPORT_LEN);
    }
    stream_peaks(report, held);
}

static int history_hist(ReportHistory *held, const int *histogram, int len, double segment,
                        double at_ms)
{
    if (!histogram || len <= 0) return 0;
    if (held->hist_len && held->hist_len != len) return 0;
    if (!held->hist_step) held->hist_step = 1000.0;
    if (held->hist_count && at_ms - held->hist_at[held->hist_count - 1] < held->hist_step - 1.0)
        return 0;
    int thinned = 0;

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
            thinned = 1;
        } else {
            unsigned short *hist = realloc(held->hist, (size_t)room * len * sizeof *hist);
            double *at, *segment_at;

            if (!hist) return 0;
            held->hist = hist;
            at = realloc(held->hist_at, (size_t)room * sizeof *at);
            if (!at) return 0;
            held->hist_at = at;
            segment_at = realloc(held->hist_segment, (size_t)room * sizeof *segment_at);
            if (!segment_at) return 0;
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
    return thinned ? 2 : 1;
}

void report_hist(Report *report, int member, const int *histogram, int len, double segment,
                 double at_ms)
{
    ReportMember *held;
    int result;

    if (!report || member < 0 || member >= report->member_count) return;
    held = &report->members[member];
    result = history_hist(&held->history, histogram, len, segment, at_ms);
    if (!report->folder[0]) return;
    if (result == 2) rewrite_history_stream(report, held);
    else if (result == 1) {
        ensure_history_stream(report, held);
        append_history_stream(report, held);
    }
}

static void flush_wave_buckets(ReportMember *held)
{
    if (!held->wf_pending || !held->data_file) return;
    const void *one = held->wf_min_buf;
    int count = held->wf_pending;

    fputs("reportData.waveform_min.push(\"", held->data_file);
    write_base64(held->data_file, &one, &count, 1, sizeof(float));
    fputs("\");reportData.waveform_max.push(\"", held->data_file);
    one = held->wf_max_buf;
    write_base64(held->data_file, &one, &count, 1, sizeof(float));
    fputs("\");\n", held->data_file);
    held->wf_pending = 0;
}

/* One finished waveform bucket: the buckets are gathered into blocks of base64
   floats rather than one long line each, which keeps a long take's data small. */
static void write_wave_bucket(ReportMember *held)
{
    if (!held->wf_has || !held->data_file) return;
    held->wf_min_buf[held->wf_pending] = (float)((double)held->wf_low / 32768.0);
    held->wf_max_buf[held->wf_pending] = (float)((double)held->wf_high / 32768.0);
    held->wf_has = 0;
    if (++held->wf_pending == 512) flush_wave_buckets(held);
}

static void write_samples(Report *report, ReportMember *held, const float *samples, int frames,
                          int rate)
{
    open_member_streams(report, held);
    if (!held->wav) {
        char folder[1400], take[1500];

        member_dir(report, held, folder, sizeof folder);
        make_dirs(folder);
        snprintf(take, sizeof take, "%s/recording.wav", folder);
        held->wav = open_file(take, "wb");
        if (!held->wav) return;
        memcpy(held->take, take, sizeof held->take);
        write_wav_header(held->wav, rate);
    }

    for (int i = 0; i < frames; i++) {
        short value = (short)lrintf(fmaxf(-1.0f, fminf(1.0f, samples[i])) * 32767.0f);
        long long bucket = rate > 0 ? held->wf_index * 500 / rate : 0;

        fwrite(&value, 2, 1, held->wav);
        if (!held->wf_has) {
            held->wf_bucket = bucket;
            held->wf_low = held->wf_high = value;
            held->wf_has = 1;
        } else if (bucket != held->wf_bucket) {
            write_wave_bucket(held);
            held->wf_bucket = bucket;
            held->wf_low = held->wf_high = value;
            held->wf_has = 1;
        } else {
            if (value < held->wf_low) held->wf_low = value;
            if (value > held->wf_high) held->wf_high = value;
        }
        held->wf_index++;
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

static void write_number(FILE *file, double value)
{
    fprintf(file, "%.4f", value);
}

static const char BASE64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* A session's history runs to megabytes, so the characters are gathered into
   whole lines before they are written. */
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

static void write_peaks_header(FILE *file)
{
    fprintf(file, "window.reportPeaks={len:%d,tolerance_ms:0,score_min:0,score_max:0,"
                  "flux_scale:%.1f,times:[],scores:[],values:[],bands:[],quals:[],segments:[]};\n",
            REPORT_LEN, REPORT_FLUX_SCALE);
}

static void write_data_header(FILE *file)
{
    fprintf(file, "window.reportData={window_ms:%d,waveform_min:[],waveform_max:[],"
                  "rating:[],bounds:[],loops:[],patterns:[],pending:[]};\n", RATING_WINDOW_MS);
}

static void write_buffers_header(FILE *file, const Report *report, const ReportMember *member)
{
    const char *name = buffers_global(report, member);

    if (report->stems && !is_song_history(report, member))
        fputs("document.write('<script src=\"../buffers.js\"><\\/script>');\n", file);
    fprintf(file, "window.%s=window.%s||{};"
                  "%s.lags=%d;%s.frame_ms=%.6f;"
                  "%s.times=[];%s.ref_hist=[];\n",
            name, name, name, SS_LAGS, name, SS_FRAME_MS, name, name);
}

static void write_history_header(FILE *file)
{
    fputs("window.reportBuffers=window.reportBuffers||{};\n"
          "reportBuffers.solo={hist_len:0,hist:[],hist_times:[],hist_segment:[]};\n", file);
}

static void write_mark_entry(FILE *file, const ReportMark *mark)
{
    fprintf(file, "reportPeaks.times.push(");
    write_number(file, mark->at);
    fputs(");reportPeaks.scores.push(", file);
    write_number(file, mark->score);
    fputs(");reportPeaks.values.push(", file);
    write_number(file, mark->peak);
    fputs(");reportPeaks.segments.push(", file);
    write_number(file, mark->segment_ms);
    fprintf(file, ");reportPeaks.bands.push(%d);reportPeaks.quals.push([", mark->band);
    for (int q = 0; q < mark->count; q++)
        fprintf(file, "%s[%.4f,%.4f,%.4f,%.4f]", q ? "," : "", mark->quals[q].ms,
                mark->quals[q].orig_ms, mark->quals[q].val, mark->tolerance_ms);
    fputs("]);\n", file);
}

#define PEAKS_PART_BYTES (16 * 1024 * 1024)
#define PHIST_CHUNK 32

static void open_peaks_part(Report *report, ReportMember *member, int header)
{
    char folder[1400];

    member_dir(report, member, folder, sizeof folder);
    make_dirs(folder);
    member->peaks_parts++;
    snprintf(member->peaks_path, sizeof member->peaks_path, "%s/peaks_%04d.js", folder,
             member->peaks_parts);
    snprintf(member->peaks_part, sizeof member->peaks_part, "%s.part", member->peaks_path);
    member->peaks_file = open_file(member->peaks_part, "wb");
    if (!member->peaks_file) {
        log_error("Could not write '%s'.\n", member->peaks_path);
        return;
    }
    if (header) write_peaks_header(member->peaks_file);
}

static void rotate_peaks(Report *report, ReportMember *member)
{
    long at;

    if (!member->peaks_file) return;
    at = ftell(member->peaks_file);
    if (at < PEAKS_PART_BYTES) return;
    if (!close_part(member->peaks_file, member->peaks_part, member->peaks_path))
        log_error("Could not write '%s'.\n", member->peaks_path);
    member->peaks_file = NULL;
    open_peaks_part(report, member, 0);
}

static void close_phist_part(ReportMember *member)
{
    if (!member->phist_file) return;
    if (!close_part(member->phist_file, member->phist_part, member->phist_path))
        log_error("Could not write '%s'.\n", member->phist_path);
    member->phist_file = NULL;
}

static void open_phist_part(Report *report, ReportMember *member)
{
    char folder[1400];

    close_phist_part(member);
    member_dir(report, member, folder, sizeof folder);
    make_dirs(folder);
    member->phist_parts++;
    snprintf(member->phist_path, sizeof member->phist_path, "%s/phist_%04d.js", folder,
             member->phist_parts);
    snprintf(member->phist_part, sizeof member->phist_part, "%s.part", member->phist_path);
    member->phist_file = open_file(member->phist_part, "wb");
    if (!member->phist_file) {
        log_error("Could not write '%s'.\n", member->phist_path);
        return;
    }
    fprintf(member->phist_file, "window.reportPeaksHistory=window.reportPeaksHistory||{};"
                               "reportPeaksHistory[%d]=[];\n", member->phist_parts);
}

static void stream_peaks(Report *report, ReportMember *member)
{
    if (!report || !member || !report->folder[0] || !member->peaks_file) return;

    while (member->marks_streamed < member->mark_count) {
        ReportMark *mark = &member->marks[member->marks_streamed];

        rotate_peaks(report, member);
        if (!member->peaks_file) break;
        if (member->marks_streamed % PHIST_CHUNK == 0) open_phist_part(report, member);
        if (member->phist_file) {
            int chunk = member->marks_streamed / PHIST_CHUNK + 1;

            fprintf(member->phist_file, "reportPeaksHistory[%d].push(\"", chunk);
            if (mark->history) {
                const void *one = mark->history;
                int count = REPORT_LEN;

                write_base64(member->phist_file, &one, &count, 1, sizeof(float));
            }
            fputs("\");\n", member->phist_file);
        }
        write_mark_entry(member->peaks_file, mark);
        /* The span rating only needs the time and score, so the large buffers go now. */
        free(mark->quals);
        free(mark->history);
        mark->quals = NULL;
        mark->history = NULL;
        mark->count = mark->cap = 0;
        member->marks_streamed++;
    }
}

#define ENV_PART_SLOTS 60000
#define CURVE_PART_TICKS 600

static void close_env_part(ReportMember *member)
{
    if (!member->env_file) return;
    if (!close_part(member->env_file, member->env_part_path, member->env_path))
        log_error("Could not write '%s'.\n", member->env_path);
    member->env_file = NULL;
}

static void close_curve_part(ReportMember *member)
{
    if (!member->curve_file) return;
    if (!close_part(member->curve_file, member->curve_part_path, member->curve_path))
        log_error("Could not write '%s'.\n", member->curve_path);
    member->curve_file = NULL;
}

static void open_env_part(Report *report, ReportMember *member, int part)
{
    char folder[1400];

    close_env_part(member);
    member_dir(report, member, folder, sizeof folder);
    make_dirs(folder);
    member->env_part = part;
    snprintf(member->env_path, sizeof member->env_path, "%s/penv_%04d.js", folder, part);
    snprintf(member->env_part_path, sizeof member->env_part_path, "%s.part", member->env_path);
    member->env_file = open_file(member->env_part_path, "wb");
    if (!member->env_file) {
        log_error("Could not write '%s'.\n", member->env_path);
        return;
    }
    fprintf(member->env_file, "window.reportPeaksEnv=window.reportPeaksEnv||{};"
                             "reportPeaksEnv[%d]={start:%d,data:[]};\n", part,
            (part - 1) * ENV_PART_SLOTS);
}

static void open_curve_part(Report *report, ReportMember *member, int part)
{
    char folder[1400];
    const char *name = curve_global(report, member);

    close_curve_part(member);
    stream_folder(report, member, folder, sizeof folder);
    make_dirs(folder);
    member->curve_part = part;
    snprintf(member->curve_path, sizeof member->curve_path, "%s/curve_%04d.js", folder, part);
    snprintf(member->curve_part_path, sizeof member->curve_part_path, "%s.part",
             member->curve_path);
    member->curve_file = open_file(member->curve_part_path, "wb");
    if (!member->curve_file) {
        log_error("Could not write '%s'.\n", member->curve_path);
        return;
    }
    fprintf(member->curve_file, "window.%s=window.%s||{};%s[%d]=[];\n", name, name, name,
            part);
}

static void stream_envelopes(Report *report, ReportMember *member)
{
    if (!report || !member || !report->folder[0] || !member->peaks_file) return;
    while (member->env_streamed < member->envelope_count) {
        int slot = member->env_streamed;
        int part = slot / ENV_PART_SLOTS + 1;
        int end = member->envelope_count;
        const void *one;
        int count;

        if (end > part * ENV_PART_SLOTS) end = part * ENV_PART_SLOTS;
        if (member->env_part != part || !member->env_file) {
            open_env_part(report, member, part);
            if (!member->env_file) { member->env_streamed = end; continue; }
        }
        one = member->envelopes + (size_t)slot * 8;
        count = (end - slot) * 8;
        fprintf(member->env_file, "reportPeaksEnv[%d].data.push(\"", part);
        write_base64(member->env_file, &one, &count, 1, sizeof(unsigned short));
        fputs("\");\n", member->env_file);
        member->env_streamed = end;
    }
}

static void stream_lines(Report *report, ReportMember *member)
{
    if (!report || !member || !report->folder[0] || !member->data_file) return;

    while (member->line_streamed < member->bound_count &&
           member->line_streamed < member->rating_count) {
        int i = member->line_streamed;

        fputs("reportData.bounds.push([", member->data_file);
        write_number(member->data_file, member->bounds[i][0]);
        fputc(',', member->data_file);
        write_number(member->data_file, member->bounds[i][1]);
        fputs("]);reportData.rating.push([", member->data_file);
        write_number(member->data_file, member->ratings[i][0]);
        fputc(',', member->data_file);
        write_number(member->data_file, member->ratings[i][1]);
        fputs("]);\n", member->data_file);
        member->line_streamed++;
    }
}

static void stream_loops(Report *report, ReportMember *member)
{
    if (!report || !member || !report->folder[0] || !member->data_file) return;

    while (member->loop_streamed < member->loop_count) {
        fputs("reportData.loops.push(", member->data_file);
        write_number(member->data_file, member->loops[member->loop_streamed++]);
        fputs(");\n", member->data_file);
    }
}

static void stream_pending(Report *report, ReportMember *member)
{
    if (!report || !member || !report->folder[0] || !member->data_file) return;

    while (member->pending_seg_streamed < member->pending_seg_count) {
        int i = member->pending_seg_streamed;

        fprintf(member->data_file, "reportData.pending[%d]=[", i);
        write_number(member->data_file, member->pending_seg[i][0]);
        fputc(',', member->data_file);
        write_number(member->data_file, member->pending_seg[i][1]);
        fputc(',', member->data_file);
        write_number(member->data_file, member->pending_seg[i][2]);
        fputs("];\n", member->data_file);
        member->pending_seg_streamed++;
    }
}

static void stream_pattern_change(Report *report, ReportMember *member, int old_count,
                                  double old_to)
{
    if (!report || !member || !report->folder[0] || !member->streams_open ||
        !member->data_file)
        return;
    if (member->pattern_count > old_count) {
        int i = member->pattern_count - 1;

        fprintf(member->data_file,
                "reportData.patterns.push({from_ms:%.1f,to_ms:%.1f});\n",
                member->patterns[i][0], member->patterns[i][1]);
    } else if (member->pattern_count == old_count && member->pattern_count > 0) {
        int i = member->pattern_count - 1;

        if (member->patterns[i][1] != old_to)
            fprintf(member->data_file,
                    "reportData.patterns[%d]={from_ms:%.1f,to_ms:%.1f};\n", i,
                    member->patterns[i][0], member->patterns[i][1]);
    }
}

/* Each member keeps its own solo lag curve and histogram in its folder. A stems
   report also keeps the song's at the report folder. */
static int ensure_buffers_stream(Report *report, ReportMember *member)
{
    char folder[1400], path[1500];

    if (!report || !member || !report->folder[0]) return 0;
    if (!report->stems && member == &report->song_history) return 0;
    if (member->buffers_file) return 1;
    stream_folder(report, member, folder, sizeof folder);
    make_dirs(folder);
    snprintf(path, sizeof path, "%s/buffers.js", folder);
    snprintf(member->buffers_path, sizeof member->buffers_path, "%s", path);
    snprintf(member->buffers_part, sizeof member->buffers_part, "%s.part", path);
    member->buffers_file = open_file(member->buffers_part, "wb");
    if (!member->buffers_file) {
        log_error("Could not write '%s'.\n", path);
        return 0;
    }
    write_buffers_header(member->buffers_file, report, member);
    return 1;
}

static void stream_buffers(Report *report, ReportMember *member, int final)
{
    int limit;
    const char *bname, *cname;

    if (!ensure_buffers_stream(report, member)) return;
    bname = buffers_global(report, member);
    cname = curve_global(report, member);
    limit = final ? member->tick_count
                  : (member->tick_count > 0 ? member->tick_count - 1 : 0);
    while (member->curve_streamed < limit) {
        int slot = member->curve_streamed;
        int part = slot / CURVE_PART_TICKS + 1;
        int end = limit < part * CURVE_PART_TICKS ? limit : part * CURVE_PART_TICKS;
        const void *one;
        int count;

        if (member->curve_part != part || !member->curve_file) {
            open_curve_part(report, member, part);
            if (!member->curve_file) { member->curve_streamed = end; continue; }
        }
        one = member->curves + (size_t)slot * SS_LAGS;
        count = (end - slot) * SS_LAGS;
        fprintf(member->curve_file, "%s[%d].push(\"", cname, part);
        write_base64(member->curve_file, &one, &count, 1, 1);
        fputs("\");\n", member->curve_file);
        member->curve_streamed = end;
    }
    while (member->hist_streamed < member->hist_count) {
        int i = member->hist_streamed;
        const void *one = member->hist + (size_t)i * SS_LAGS;
        int count = SS_LAGS;

        fprintf(member->buffers_file, "%s.times.push(", bname);
        write_number(member->buffers_file, member->hist_at[i]);
        fprintf(member->buffers_file, ");%s.ref_hist.push(\"", bname);
        write_base64(member->buffers_file, &one, &count, 1, sizeof(unsigned short));
        fputs("\");\n", member->buffers_file);
        member->hist_streamed++;
    }
    if (final) {
        close_curve_part(member);
        fprintf(member->buffers_file, "%s.ticks=%d;\n", bname, member->curve_streamed);
    }
}

static void write_history_entry(FILE *file, ReportHistory *held, int i, const char *name)
{
    const void *one = held->hist + (size_t)i * held->hist_len;
    int count = held->hist_len;

    fprintf(file, "reportBuffers.%s.hist_times.push(", name);
    write_number(file, held->hist_at[i]);
    fprintf(file, ");reportBuffers.%s.hist_segment.push(", name);
    write_number(file, held->hist_segment[i]);
    fprintf(file, ");reportBuffers.%s.hist.push(\"", name);
    write_base64(file, &one, &count, 1, sizeof(unsigned short));
    fputs("\");\n", file);
}

/* Each member's solo history is written once a second to its own history.js. When
   its cap thins it, the file is rebuilt in place so the page sees the same thinned
   list. */
static void stream_history(Report *report, ReportMember *member)
{
    ReportHistory *held = &member->history;

    if (!report->folder[0] || !member->history_open || !member->history_file) return;
    while (member->history_streamed < held->hist_count) {
        if (held->hist_len > 0)
            write_history_entry(member->history_file, held, member->history_streamed, "solo");
        member->history_streamed++;
    }
}

static void ensure_history_stream(Report *report, ReportMember *member)
{
    char folder[1400];

    if (!report || !member || !report->folder[0] || member->history_open) return;
    member_dir(report, member, folder, sizeof folder);
    make_dirs(folder);
    snprintf(member->history_path, sizeof member->history_path, "%s/history.js", folder);
    snprintf(member->history_part, sizeof member->history_part, "%s.part", member->history_path);
    member->history_file = open_file(member->history_part, "wb");
    if (!member->history_file) {
        log_error("Could not write '%s'.\n", member->history_path);
        return;
    }
    write_history_header(member->history_file);
    member->history_open = 1;
    member->history_streamed = 0;
    stream_history(report, member);
}

static void rewrite_history_stream(Report *report, ReportMember *member)
{
    if (!report || !member || !report->folder[0]) return;
    if (member->history_file) {
        fclose(member->history_file);
        member->history_file = NULL;
    }
    member->history_open = 0;
    ensure_history_stream(report, member);
}

static void append_history_stream(Report *report, ReportMember *member)
{
    stream_history(report, member);
}

static void open_member_streams(Report *report, ReportMember *member)
{
    char folder[1400], path[1500], part[1520];
    FILE *file;

    if (!report || !member || !report->folder[0] || member->streams_open) return;
    member_dir(report, member, folder, sizeof folder);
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
    ensure_history_stream(report, member);

    open_peaks_part(report, member, 1);

    snprintf(member->data_path, sizeof member->data_path, "%s/report_data.js", folder);
    snprintf(member->data_part, sizeof member->data_part, "%s.part", member->data_path);
    member->data_file = open_file(member->data_part, "wb");
    if (member->data_file) write_data_header(member->data_file);
    else log_error("Could not write '%s'.\n", member->data_path);

    member->streams_open = 1;
    stream_peaks(report, member);
    stream_envelopes(report, member);
    stream_lines(report, member);
    stream_loops(report, member);
    stream_pending(report, member);
    stream_buffers(report, member, 0);
    if (member->data_file) {
        for (int i = 0; i < member->pattern_count; i++)
            fprintf(member->data_file,
                    "reportData.patterns.push({from_ms:%.1f,to_ms:%.1f});\n",
                    member->patterns[i][0], member->patterns[i][1]);
    }
}

static void finalize_member(Report *report, ReportMember *member, int rate)
{
    open_member_streams(report, member);
    write_wave_bucket(member);
    flush_wave_buckets(member);
    stream_peaks(report, member);
    stream_envelopes(report, member);
    stream_lines(report, member);
    stream_loops(report, member);
    stream_pending(report, member);
    stream_buffers(report, member, 1);
    stream_history(report, member);
    if (member->history_open && member->history_file) {
        if (member->history.hist_len)
            fprintf(member->history_file, "reportBuffers.solo.hist_len=%d;\n",
                    member->history.hist_len);
        if (!close_part(member->history_file, member->history_part, member->history_path))
            log_error("Could not write '%s'.\n", member->history_path);
        member->history_file = NULL;
        member->history_open = 0;
    }
    close_wav(member);
    close_phist_part(member);
    close_env_part(member);

    if (member->peaks_file) {
        fprintf(member->peaks_file,
                "reportPeaks.tolerance_ms=%.4f;reportPeaks.score_min=%.6f;"
                "reportPeaks.score_max=%.6f;reportPeaks.env_slots=%d;\n",
                report->tolerance, report->score_min, report->score_max, member->envelope_count);
        if (!close_part(member->peaks_file, member->peaks_part, member->peaks_path))
            log_error("Could not write '%s'.\n", member->peaks_path);
        member->peaks_file = NULL;

        char folder[1400], path[1500], part[1520];

        member_dir(report, member, folder, sizeof folder);
        snprintf(path, sizeof path, "%s/peaks.js", folder);
        FILE *loader = open_part(path, part, sizeof part);
        if (loader) {
            for (int i = 1; i <= member->peaks_parts; i++)
                fprintf(loader, "document.write('<script src=\"peaks_%04d.js\"><\\/script>');\n",
                        i);
            if (!close_part(loader, part, path)) log_error("Could not write '%s'.\n", path);
        } else log_error("Could not write '%s'.\n", path);
    }
    if (member->data_file) {
        int r = member->rate ? member->rate : rate;
        double segment = member->last_segment;

        fprintf(member->data_file,
                "reportData.title=\"%s\";reportData.member=\"%s\";reportData.track=\"%s\";"
                "reportData.instance=\"%s\";reportData.stems=%d;"
                "reportData.total_dur_s=%.4f;reportData.timeline_step_ms=100;"
                "reportData.sample_rate=%d;reportData.lags=%d;reportData.frame_ms=%.6f;"
                "reportData.lag_from_ms=%.6f;reportData.segment_ms=%.4f;"
                "reportData.segment_source=\"%s\";reportData.tolerance_ms=%.4f;"
                "reportData.start_ms=%.4f;reportData.audio=\"%s\";\n",
                report->title[0] ? report->title
                    : (member->track[0] ? member->track : member->name),
                member->name, member->track,
                report->instance, report->stems,
                member->take_ms > 0.0 ? member->take_ms / 1000.0 : report_clock(report) / 1000.0,
                r, SS_LAGS, SS_FRAME_MS, SS_LO * SS_FRAME_MS, segment,
                "solo", report->tolerance,
                report->start_set ? report->start_ms
                    : (report->stems ? member->history_start : 0.0),
                member->take[0] ? "recording.wav" : "");
        if (report->hard_tolerance > 0.0)
            fprintf(member->data_file, "reportData.hard_tolerance_ms=%.4f;\n",
                    report->hard_tolerance);
        if (!close_part(member->data_file, member->data_part, member->data_path))
            log_error("Could not write '%s'.\n", member->data_path);
        member->data_file = NULL;
    }
    if (member->buffers_file) {
        if (!close_part(member->buffers_file, member->buffers_part, member->buffers_path))
            log_error("Could not write '%s'.\n", member->buffers_path);
        member->buffers_file = NULL;
    }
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

static int path_exists(const char *path)
{
    wchar_t wide[2200];

    wide_path(path, wide, 2200, 1);
    return wide[0] && GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
}

static int report_finished(const char *dir)
{
    char path[1700];

    snprintf(path, sizeof path, "%s/report.html", dir);
    if (!path_exists(path)) return 0;
    snprintf(path, sizeof path, "%s/report_data.js", dir);
    return path_exists(path);
}

static void add_link(char ***items, int *count, int *alloc, const char *rel)
{
    if (*count == *alloc) {
        int grown = *alloc ? *alloc * 2 : 16;
        char **bigger = realloc(*items, (size_t)grown * sizeof *bigger);

        if (!bigger) return;
        *items = bigger;
        *alloc = grown;
    }
    (*items)[*count] = malloc(strlen(rel) + 1);
    if ((*items)[*count]) {
        strcpy((*items)[*count], rel);
        (*count)++;
    }
}

static void scan_reports(const char *dir, const char *rel, int depth, char ***items, int *count,
                         int *alloc)
{
    char pattern[1700], child[1700], childrel[1400];
    wchar_t wide[2200];
    WIN32_FIND_DATAW entry;
    HANDLE find;

    if (report_finished(dir)) {
        if (!rel[0]) add_link(items, count, alloc, "report.html");
        else {
            snprintf(childrel, sizeof childrel, "%s/report.html", rel);
            add_link(items, count, alloc, childrel);
        }
        return;
    }
    if (depth >= 2) return;
    snprintf(pattern, sizeof pattern, "%s/*", dir);
    wide_path(pattern, wide, sizeof wide / sizeof *wide, 1);
    find = FindFirstFileW(wide, &entry);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        char name[512];

        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        narrow_path(entry.cFileName, name, sizeof name);
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        snprintf(child, sizeof child, "%s/%s", dir, name);
        if (rel[0]) snprintf(childrel, sizeof childrel, "%s/%s", rel, name);
        else snprintf(childrel, sizeof childrel, "%s", name);
        scan_reports(child, childrel, depth + 1, items, count, alloc);
    } while (FindNextFileW(find, &entry));
    FindClose(find);
}

static int compare_links(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* One index for the session, written by each instance that finishes: every finished
   report in the session's folder is listed, so whichever finishes last lists them all. */
static void write_index(Report *report)
{
    char path[1500], part[1520], lines[1600], *links = NULL;
    char **items = NULL;
    int count = 0, alloc = 0;
    size_t length = 0, size = 0;
    const char *slash = strrchr(report->session, '/'), *back = strrchr(report->session, '\\');
    const char *cut = slash > back ? slash : back;
    const char *leaf = cut ? cut + 1 : report->session;

    snprintf(lines, sizeof lines, "<p>Session: %s</p>", leaf);
    scan_reports(report->session, "", 0, &items, &count, &alloc);
    qsort(items, (size_t)count, sizeof *items, compare_links);
    for (int i = 0; i < count; i++) {
        const char *rel = items[i];
        size_t len = strlen(rel);
        char entry[1700];

        if (len > 12) len -= 12; /* "/report.html" */
        snprintf(entry, sizeof entry, "<li><a href=\"%s\">%.*s</a></li>", rel, (int)len, rel);
        if (!append_link(&links, &length, &size, entry)) break;
    }
    for (int i = 0; i < count; i++) free(items[i]);
    free(items);
    snprintf(path, sizeof path, "%s/index.html", report->session);
    FILE *file = open_part(path, part, sizeof part);
    if (!file) {
        log_error("Could not write '%s'.\n", path);
        free(links);
        return;
    }
    fprintf(file, INDEX_PAGE, lines, links ? links : "");
    free(links);
    if (!close_part(file, part, path)) log_error("Could not write '%s'.\n", path);
}

static void finalize_report_files(Report *report)
{
    ULONGLONG started = GetTickCount64(), at;

    if (!report) return;
    use_folder(report, NULL);
    log_trace("report: finalizing '%s' with %d members\n", report->session, report->member_count);

    if (report->stems && !report->flat) {
        stream_buffers(report, &report->song_history, 1);
        if (report->song_history.buffers_file) {
            if (!close_part(report->song_history.buffers_file,
                            report->song_history.buffers_part,
                            report->song_history.buffers_path))
                log_error("Could not write '%s'.\n", report->song_history.buffers_path);
            report->song_history.buffers_file = NULL;
        }
    }

    log_trace("report: shared files done after %llu ms\n",
              (unsigned long long)(GetTickCount64() - started));

    for (int i = 0; i < report->member_count; i++) {
        at = GetTickCount64();
        finalize_member(report, &report->members[i], report->rate);
        log_trace("report: member '%s' done after %llu ms\n", report->members[i].name,
                  (unsigned long long)(GetTickCount64() - at));
    }

    /* The log is small and still growing, so it goes down after the files. */
    copy_log();
    write_index(report);
    copy_tool(report, "reanalyze_report.exe");
    copy_tool(report, "stem_loop_player.py");
    if (report->song[0]) stamp_folder(report->root);
    log_trace("report: all files done after %llu ms\n",
              (unsigned long long)(GetTickCount64() - started));
}

int report_finish(Report *report)
{
    if (!report) return -1;
    finalize_report_files(report);
    report_close(report);
    return 0;
}

const char *report_session_folder(const Report *report)
{
    return report ? report->session : "";
}
