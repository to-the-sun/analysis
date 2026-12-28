/* Reanalyzes one report folder's recording with a chosen hard qualifier tolerance.
   Drag a report folder onto the executable, pick ±9, ±19, ±29 or ±39 ms, and it
   writes a new report folder beside the old one, named for the tolerance. */

#if !defined(_WIN64)
#error "reanalyze_report is a 64-bit Windows program"
#endif

#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <shellapi.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../analysis/cumulative_flux.h"
#include "../analysis/selfsimilarity/selfsimilarity.h"
#include "rating_grid.h"
#include "report.h"
#define DR_WAV_IMPLEMENTATION
#include "../analysis/dr_wav.h"

/* report.c's log hooks; the tool reports its own failures in a message box. */
static char report_error[2048];

void log_error(const char *format, ...)
{
    va_list args;
    size_t used = strlen(report_error);

    if (used + 1 >= sizeof report_error) return;
    va_start(args, format);
    vsnprintf(report_error + used, sizeof report_error - used, format, args);
    va_end(args);
}

void log_trace(const char *format, ...) { (void)format; }
void stamp_folder(const wchar_t *folder) { (void)folder; }

static wchar_t failure[1024];
static HWND statusWindow, statusText;
static const wchar_t *statusTextLabel = L"Reanalyzing...";

static void fail(const wchar_t *format, ...)
{
    va_list args;

    va_start(args, format);
    vswprintf(failure, sizeof failure / sizeof *failure, format, args);
    va_end(args);
}

static wchar_t *long_path(const wchar_t *path)
{
    size_t length = wcslen(path);
    wchar_t *out;

    if (!wcsncmp(path, L"\\\\?\\", 4)) {
        out = malloc((length + 1) * sizeof *out);
        if (out) wcscpy(out, path);
        return out;
    }
    out = malloc((length + 8) * sizeof *out);
    if (!out) return NULL;
    if (path[0] == L'\\' && path[1] == L'\\')
        swprintf(out, length + 8, L"\\\\?\\UNC\\%ls", path + 2);
    else
        swprintf(out, length + 8, L"\\\\?\\%ls", path);
    for (wchar_t *p = out + 4; *p; p++)
        if (*p == L'/') *p = L'\\';
    return out;
}

static int folder_exists(const wchar_t *path)
{
    wchar_t *lp = long_path(path);
    DWORD attr = lp ? GetFileAttributesW(lp) : INVALID_FILE_ATTRIBUTES;

    free(lp);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

static int delete_tree(const wchar_t *path)
{
    wchar_t *lp = long_path(path), *pattern, *child;
    WIN32_FIND_DATAW entry;
    HANDLE find;
    DWORD attr;
    size_t length;
    int ok;

    if (!lp) return 0;
    attr = GetFileAttributesW(lp);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        free(lp);
        return 1;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        ok = DeleteFileW(lp) != 0;
        free(lp);
        return ok;
    }
    length = wcslen(lp);
    pattern = malloc((length + 3) * sizeof *pattern);
    if (!pattern) {
        free(lp);
        return 0;
    }
    swprintf(pattern, length + 3, L"%ls\\*", lp);
    find = FindFirstFileW(pattern, &entry);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L".."))
                continue;
            child = malloc((length + wcslen(entry.cFileName) + 2) * sizeof *child);
            if (!child) continue;
            swprintf(child, length + wcslen(entry.cFileName) + 2, L"%ls\\%ls", lp,
                     entry.cFileName);
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) delete_tree(child);
            else DeleteFileW(child);
            free(child);
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }
    free(pattern);
    ok = RemoveDirectoryW(lp) != 0;
    free(lp);
    return ok;
}

static char *read_text(const wchar_t *path)
{
    wchar_t *lp = long_path(path);
    FILE *file;
    long size;
    char *text;

    if (!lp) return NULL;
    file = _wfopen(lp, L"rb");
    free(lp);
    if (!file) return NULL;
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    fseek(file, 0, SEEK_SET);
    text = size >= 0 ? malloc((size_t)size + 1) : NULL;
    if (!text) {
        fclose(file);
        return NULL;
    }
    text[fread(text, 1, (size_t)size, file)] = 0;
    fclose(file);
    return text;
}

static int data_string(const char *text, const char *key, char *out, size_t size)
{
    char needle[128];
    const char *at = NULL, *p = text, *end;

    snprintf(needle, sizeof needle, "reportData.%s=\"", key);
    while ((p = strstr(p, needle))) {
        at = p;
        p += strlen(needle);
    }
    if (!at) return 0;
    p = at + strlen(needle);
    end = strchr(p, '"');
    if (!end || (size_t)(end - p) >= size) return 0;
    memcpy(out, p, (size_t)(end - p));
    out[end - p] = 0;
    return 1;
}

static double data_number(const char *text, const char *key, double fallback)
{
    char needle[128];
    const char *at = NULL, *p = text;

    snprintf(needle, sizeof needle, "reportData.%s=", key);
    while ((p = strstr(p, needle))) {
        at = p;
        p += strlen(needle);
    }
    return at ? strtod(at + strlen(needle), NULL) : fallback;
}

static void strip_tolerance_suffix(char *text)
{
    char *open = NULL, *p = text;

    while ((p = strstr(p, " ("))) open = p++;
    if (!open) return;
    int ms, used = 0;
    if (sscanf(open, " (%d ms tolerance)%n", &ms, &used) == 1 && open[used] == 0)
        *open = 0;
}

typedef struct {
    double *at;
    int count, alloc;
} TimeList;

static void add_time(TimeList *list, double at)
{
    if (list->count == list->alloc) {
        int grown = list->alloc ? list->alloc * 2 : 32;
        double *bigger = realloc(list->at, (size_t)grown * sizeof *bigger);

        if (!bigger) return;
        list->at = bigger;
        list->alloc = grown;
    }
    list->at[list->count++] = at;
}

static void read_loops(const char *text, TimeList *loops)
{
    const char *needle = "reportData.loops.push(", *p = text;

    while ((p = strstr(p, needle))) {
        p += strlen(needle);
        add_time(loops, strtod(p, NULL));
    }
}

static int base64_byte(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t decode_base64(const char *text, size_t length, unsigned char *out, size_t cap)
{
    unsigned value = 0;
    int bits = 0;
    size_t used = 0;

    for (size_t i = 0; i < length; i++) {
        int digit = base64_byte((unsigned char)text[i]);

        if (digit < 0) break;
        value = (value << 6) | (unsigned)digit;
        bits += 6;
        if (bits < 8) continue;
        bits -= 8;
        if (used < cap) out[used] = (unsigned char)(value >> bits);
        used++;
    }
    return used < cap ? used : cap;
}

/* Each curve row is one 100 ms tick; a row of zeros after nonzero rows is where
   the live app restarted the member's self-similarity on a sound change. */
static void read_sound_changes(const wchar_t *source, TimeList *changes)
{
    wchar_t path[2200];
    unsigned char *row = malloc(SS_LAGS);
    size_t used = 0;
    int row_index = 0, seen = 0, zero_run = 0;

    for (int part = 1; row && part < 10000; part++) {
        swprintf(path, sizeof path / sizeof *path, L"%ls\\curve_%04d.js", source, part);
        char *text = read_text(path);
        if (!text) break;
        const char *p = text;

        while ((p = strstr(p, "push(\""))) {
            p += 6;
            const char *end = strchr(p, '"');
            if (!end) break;
            size_t length = (size_t)(end - p), cap = length / 4 * 3 + 4;
            unsigned char *decoded = malloc(cap);

            if (decoded) {
                size_t got = decode_base64(p, length, decoded, cap);

                for (size_t i = 0; i < got; i++) {
                    row[used++] = decoded[i];
                    if (used < SS_LAGS) continue;
                    int nonzero = 0;
                    for (int k = 0; k < SS_LAGS; k++)
                        if (row[k]) {
                            nonzero = 1;
                            break;
                        }
                    if (nonzero) {
                        seen = 1;
                        zero_run = 0;
                    } else if (seen && !zero_run) {
                        add_time(changes, (double)(row_index - 1) * 100.0);
                        zero_run = 1;
                    }
                    used = 0;
                    row_index++;
                }
                free(decoded);
            }
            p = end + 1;
        }
        free(text);
    }
    free(row);
}

static float *load_recording(const wchar_t *path, int *rate, drwav_uint64 *frames)
{
    drwav wav;
    wchar_t *lp = long_path(path);
    float *interleaved, *mono;
    unsigned channels;

    if (!lp) return NULL;
    if (!drwav_init_file_w(&wav, lp, NULL)) {
        free(lp);
        return NULL;
    }
    free(lp);
    *rate = (int)wav.sampleRate;
    channels = wav.channels;
    *frames = wav.totalPCMFrameCount;
    if (*rate <= 0 || !channels || !*frames) {
        drwav_uninit(&wav);
        return NULL;
    }
    interleaved = malloc((size_t)*frames * channels * sizeof *interleaved);
    if (!interleaved) {
        drwav_uninit(&wav);
        return NULL;
    }
    drwav_uint64 got = drwav_read_pcm_frames_f32(&wav, *frames, interleaved);
    drwav_uninit(&wav);
    if (got != *frames) {
        free(interleaved);
        return NULL;
    }
    if (channels == 1) return interleaved;
    mono = malloc((size_t)got * sizeof *mono);
    if (mono) {
        for (drwav_uint64 i = 0; i < got; i++) {
            float sum = 0.0f;
            for (unsigned c = 0; c < channels; c++)
                sum += interleaved[i * channels + c];
            mono[i] = sum / (float)channels;
        }
    }
    free(interleaved);
    return mono;
}

static void rating_mark(RatingPeak **marks, int *count, int *alloc,
                        const ChunkAnalysisResult *chunk)
{
    for (int p = 0; p < chunk->peak_list.num_peaks; p++) {
        const PeakResult *peak = &chunk->peak_list.peaks[p];

        if (*count == *alloc) {
            int grown = *alloc ? *alloc * 2 : 256;
            RatingPeak *bigger = realloc(*marks, (size_t)grown * sizeof *bigger);

            if (!bigger) return;
            *marks = bigger;
            *alloc = grown;
        }
        (*marks)[*count].at = peak->time * 1000.0;
        (*marks)[*count].score = peak->total_score;
        (*count)++;
    }
}

static void set_status(const wchar_t *text)
{
    if (statusWindow && statusText) {
        SetWindowTextW(statusText, text);
        UpdateWindow(statusText);
    }
}

static void pump_messages(void)
{
    MSG msg;

    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static int replay_recording(const wchar_t *source, const wchar_t *target_w,
                            const char *target_utf8, const char *instance,
                            const char *member, const char *track, const char *title,
                            int stems, int tolerance_ms, double start_ms)
{
    wchar_t recording[2200], data_path[2200];
    drwav_uint64 frames = 0;
    int rate = 0, member_index;
    TimeList loops = {0}, changes = {0};

    swprintf(recording, sizeof recording / sizeof *recording, L"%ls\\recording.wav", source);
    float *samples = load_recording(recording, &rate, &frames);
    if (!samples) {
        fail(L"The report folder has no readable recording.wav.");
        return 0;
    }
    swprintf(data_path, sizeof data_path / sizeof *data_path, L"%ls\\report_data.js", source);
    char *old_data = read_text(data_path);
    if (old_data) {
        read_loops(old_data, &loops);
        free(old_data);
    }
    read_sound_changes(source, &changes);

    Report *report = report_replay(target_utf8, instance, member, track, title, stems, rate,
                                   start_ms, (double)tolerance_ms);
    if (!report) {
        free(loops.at);
        free(changes.at);
        free(samples);
        fail(L"Could not create the new report folder.");
        return 0;
    }
    member_index = report_own(report);

    SelfSimilarity *module = ss_create(1);
    int ss_member = module ? ss_add(module) : -1;
    TransientAnalyzer *analyzer = analyzer_create(1.0, NULL, NULL, NULL, NULL,
                                                   RATING_WINDOW_MS, RATING_BANDS);
    ChunkAnalysisResult *chunk = calloc(1, sizeof *chunk);
    int step = rate / 10;
    if (step < 1) step = 1;
    float *block = calloc((size_t)step, sizeof *block);
    RatingPeak *marks = NULL;
    int markCount = 0, markAlloc = 0;
    Pattern pattern;
    long long analyzed = 0;
    int hop = rate / 1000;
    if (hop < 1) hop = 1;

    memset(&pattern, 0, sizeof pattern);
    double frame_ms = 1000.0 * (double)hop / (double)rate;
    int tol_idx = (int)llround((double)tolerance_ms / frame_ms);
    double hard_tolerance_ms = (double)tol_idx * frame_ms;

    if (!module || ss_member < 0 || !analyzer || !chunk || !block || member_index < 0) {
        fail(L"Could not start the analyzers for the recording.");
        goto failed;
    }
    analyzer_set_sample_rate(analyzer, rate);
    analyzer->tolerance = hard_tolerance_ms;

    drwav_uint64 blocks = (frames + (drwav_uint64)step - 1) / (drwav_uint64)step;
    int loop_index = 0, change_index = 0;
    for (drwav_uint64 b = 0; b < blocks; b++) {
        drwav_uint64 at = b * (drwav_uint64)step;
        drwav_uint64 left = frames > at ? frames - at : 0;
        int fill = left < (drwav_uint64)step ? (int)left : step;
        SsReading song;
        RatingReading reading;

        double take_before = report_taken(report, member_index);
        while (change_index < changes.count &&
               changes.at[change_index] <= take_before + 0.5) {
            if (pattern.active) {
                pattern_finish(&pattern);
                report_pattern(report, member_index, pattern.done.from, pattern.done.to,
                               pattern.clock);
                pattern.fresh = 0;
                pattern.grid = 0.0;
            } else memset(&pattern, 0, sizeof pattern);
            ss_free(module, ss_member);
            ss_member = ss_add(module);
            analyzer_destroy(analyzer);
            analyzer = analyzer_create(1.0, NULL, NULL, NULL, NULL, RATING_WINDOW_MS,
                                       RATING_BANDS);
            free(marks);
            marks = NULL;
            markCount = markAlloc = 0;
            analyzed = 0;
            change_index++;
            if (ss_member < 0 || !analyzer) {
                fail(L"Could not restart the analyzers at a sound change.");
                goto failed;
            }
            analyzer_set_sample_rate(analyzer, rate);
            analyzer->tolerance = hard_tolerance_ms;
        }

        memset(block, 0, (size_t)step * sizeof *block);
        if (fill > 0) memcpy(block, samples + at, (size_t)fill * sizeof *block);
        report_take(report, member_index, block, step, rate);
        ss_push(module, ss_member, block, step, rate);
        ss_tick(module);
        int found = ss_read(module, ss_member, &song);
        if (found) {
            song.segment = round(song.segment);
            report_tick(report, member_index, &song);
        }
        int block_start = (int)(analyzed / hop);
        int start = block_start - RATING_ANALYZER_DELAY;
        double frame = analyzer->frame_duration_ms;
        double end = (double)(start + 100) * frame;
        double audio_end = report_taken(report, member_index);
        double audio_start = audio_end - (double)step * 1000.0 / (double)rate;
        double analyzer_at = audio_start + (double)(start + 100 - block_start) * frame;

        analyzer_analyze_chunk(analyzer, block, step, rate, 0, start, chunk);
        analyzed += step;
        reading.segment = found ? song.segment : 0.0;
        reading.at = (double)analyzed * 1000.0 / (double)rate;
        report_chunk(report, member_index, chunk, end, analyzer_at);
        report_hist(report, member_index, analyzer->private_lag_histogram,
                    RATING_WINDOW_MS + 1, chunk->metrics.lag_histogram_ms, audio_end);
        rating_mark(&marks, &markCount, &markAlloc, chunk);
        int looped = 0;
        double loop_at = 0.0;
        while (loop_index < loops.count && loops.at[loop_index] <= audio_end + 0.5) {
            looped = 1;
            loop_at = loops.at[loop_index] - (audio_end - reading.at);
            loop_index++;
        }
        pattern_tick(&pattern, &reading, marks, markCount, report, member_index, looped,
                     loop_at);
        report_pending(report, member_index,
                       pattern.switchAt > 0.0 ? pattern.switchAt : pattern.line,
                       reading.segment, reading.at);
        if (pattern.fresh) {
            pattern.fresh = 0;
            report_pattern(report, member_index, pattern.done.from, pattern.done.to,
                           reading.at);
        }
        if ((b & 15) == 0 || b + 1 == blocks) {
            wchar_t status[160];
            swprintf(status, sizeof status / sizeof *status,
                     L"Reanalyzing at \x00B1" L"%d ms... %d%%", tolerance_ms,
                     (int)((b + 1) * 100 / blocks));
            set_status(status);
            pump_messages();
        }
    }

    report_finish(report);
    free(marks);
    free(block);
    free(chunk);
    analyzer_destroy(analyzer);
    ss_destroy(module);
    free(samples);
    free(loops.at);
    free(changes.at);
    if (!folder_exists(target_w) || report_error[0]) {
        fail(L"Could not finish the new report: %hs", report_error);
        return 0;
    }
    return 1;

failed:
    report_finish(report);
    free(marks);
    free(block);
    free(chunk);
    analyzer_destroy(analyzer);
    ss_destroy(module);
    free(samples);
    free(loops.at);
    free(changes.at);
    return 0;
}

static int tolerance_choice;

static LRESULT CALLBACK choice_proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_COMMAND: {
        int id = LOWORD(wParam);

        if (id == 9 || id == 19 || id == 29 || id == 39) {
            tolerance_choice = id;
            DestroyWindow(window);
        } else if (id == IDCANCEL) {
            tolerance_choice = 0;
            DestroyWindow(window);
        }
        return 0;
    }
    case WM_CLOSE:
        tolerance_choice = 0;
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

static LRESULT CALLBACK status_proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProcW(window, message, wParam, lParam);
}

static void apply_font(HWND control)
{
    SendMessageW(control, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
}

static int choose_tolerance(HINSTANCE instance)
{
    static const wchar_t *labels[] = {L"\x00B1" L"9 ms", L"\x00B1" L"19 ms",
                                      L"\x00B1" L"29 ms", L"\x00B1" L"39 ms"};
    static const int values[] = {9, 19, 29, 39};
    WNDCLASSW cls;
    HWND window, prompt;
    MSG msg;
    int width = 390, height = 226;
    int x = (GetSystemMetrics(SM_CXSCREEN) - width) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - height) / 2;

    memset(&cls, 0, sizeof cls);
    cls.lpfnWndProc = choice_proc;
    cls.hInstance = instance;
    cls.hCursor = LoadCursorW(NULL, (LPCWSTR)(ULONG_PTR)IDC_ARROW);
    cls.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    cls.lpszClassName = L"RestlessReanalyzeChoice";
    RegisterClassW(&cls);

    tolerance_choice = 0;
    window = CreateWindowExW(WS_EX_DLGMODALFRAME, cls.lpszClassName,
                             L"Reanalyze report - choose tolerance",
                             WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, x, y, width,
                             height, NULL, NULL, instance, NULL);
    if (!window) return 0;
    prompt = CreateWindowExW(0, L"STATIC", L"Choose the qualifier tolerance for the new report:",
                             WS_CHILD | WS_VISIBLE | SS_CENTER, 16, 18, width - 32, 34, window,
                             NULL, instance, NULL);
    apply_font(prompt);
    for (int i = 0; i < 4; i++) {
        HWND button = CreateWindowExW(0, L"BUTTON", labels[i],
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                      (i == 0 ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                                      24 + (i % 2) * 174, 66 + (i / 2) * 58, 168, 46, window,
                                      (HMENU)(INT_PTR)values[i], instance, NULL);
        apply_font(button);
    }
    HWND cancel = CreateWindowExW(0, L"BUTTON", L"Cancel",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP, width - 116, height - 58,
                                  92, 30, window, (HMENU)(INT_PTR)IDCANCEL, instance, NULL);
    apply_font(cancel);
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE)
            SendMessageW(window, WM_CLOSE, 0, 0);
        else if (!IsDialogMessageW(window, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return tolerance_choice;
}

static HWND show_status(HINSTANCE instance)
{
    WNDCLASSW cls;
    HWND window;
    int width = 440, height = 96;
    int x = (GetSystemMetrics(SM_CXSCREEN) - width) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - height) / 2;

    memset(&cls, 0, sizeof cls);
    cls.lpfnWndProc = status_proc;
    cls.hInstance = instance;
    cls.hCursor = LoadCursorW(NULL, (LPCWSTR)(ULONG_PTR)IDC_ARROW);
    cls.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    cls.lpszClassName = L"RestlessReanalyzeStatus";
    RegisterClassW(&cls);
    window = CreateWindowExW(WS_EX_TOPMOST, cls.lpszClassName, L"Reanalyze report",
                             WS_POPUP | WS_BORDER | WS_VISIBLE, x, y, width, height, NULL, NULL,
                             instance, NULL);
    if (!window) return NULL;
    statusText = CreateWindowExW(0, L"STATIC", statusTextLabel, WS_CHILD | WS_VISIBLE | SS_CENTER,
                                 10, 28, width - 20, 38, window, NULL, instance, NULL);
    apply_font(statusText);
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);
    return window;
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command_line, int show)
{
    int argc = 0;
    LPWSTR *arguments = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t source[2048], parent[2048], leaf[1024], base[1024], target[2200];
    wchar_t data_path[2200];
    char target_utf8[2200], new_title[1200], title[1024], member[1024], track[1024];
    char instance_name[1024];
    int tolerance, stems;
    double start_ms;
    char *text;

    (void)previous;
    (void)command_line;
    (void)show;
    if (!arguments || argc < 2) {
        if (arguments) LocalFree(arguments);
        MessageBoxW(NULL, L"Drag a report folder onto reanalyze_report.exe.",
                    L"Reanalyze report", MB_ICONINFORMATION | MB_OK);
        return 1;
    }
    if (!GetFullPathNameW(arguments[1], sizeof source / sizeof *source, source, NULL)) {
        LocalFree(arguments);
        MessageBoxW(NULL, L"Could not resolve the report folder path.", L"Reanalyze report",
                    MB_ICONERROR | MB_OK);
        return 1;
    }
    LocalFree(arguments);
    size_t source_length = wcslen(source);
    while (source_length > 3 && (source[source_length - 1] == L'\\' ||
                                 source[source_length - 1] == L'/'))
        source[--source_length] = 0;
    if (!folder_exists(source)) {
        MessageBoxW(NULL, L"Drag a report folder onto reanalyze_report.exe.",
                    L"Reanalyze report", MB_ICONERROR | MB_OK);
        return 1;
    }
    wchar_t *slash = wcsrchr(source, L'\\');
    if (!slash || slash == source || wcslen(slash + 1) >= sizeof leaf / sizeof *leaf) {
        MessageBoxW(NULL, L"That folder path is too long for a report folder.",
                    L"Reanalyze report", MB_ICONERROR | MB_OK);
        return 1;
    }
    wcsncpy(parent, source, (size_t)(slash - source));
    parent[slash - source] = 0;
    wcscpy(leaf, slash + 1);
    swprintf(data_path, sizeof data_path / sizeof *data_path, L"%ls\\report_data.js", source);
    text = read_text(data_path);
    if (!text) {
        MessageBoxW(NULL, L"That folder has no report_data.js. Drag a report folder written by "
                    L"Restless Virtuoso.", L"Reanalyze report", MB_ICONERROR | MB_OK);
        return 1;
    }
    title[0] = member[0] = track[0] = instance_name[0] = 0;
    data_string(text, "title", title, sizeof title);
    data_string(text, "member", member, sizeof member);
    data_string(text, "track", track, sizeof track);
    data_string(text, "instance", instance_name, sizeof instance_name);
    stems = (int)data_number(text, "stems", 0.0);
    start_ms = data_number(text, "start_ms", 0.0);
    free(text);
    if (!title[0])
        WideCharToMultiByte(CP_UTF8, 0, leaf, -1, title, sizeof title, NULL, NULL);
    if (!member[0])
        WideCharToMultiByte(CP_UTF8, 0, leaf, -1, member, sizeof member, NULL, NULL);
    strip_tolerance_suffix(title);
    wcscpy(base, leaf);
    {
        char base_utf8[1024];
        WideCharToMultiByte(CP_UTF8, 0, base, -1, base_utf8, sizeof base_utf8, NULL, NULL);
        strip_tolerance_suffix(base_utf8);
        MultiByteToWideChar(CP_UTF8, 0, base_utf8, -1, base, sizeof base / sizeof *base);
    }
    tolerance = choose_tolerance(instance);
    if (!tolerance) return 0;
    snprintf(new_title, sizeof new_title, "%s (%d ms tolerance)", title, tolerance);
    swprintf(target, sizeof target / sizeof *target, L"%ls\\%ls (%d ms tolerance)", parent,
             base, tolerance);
    int copy = 2;
    while (_wcsicmp(target, source) == 0) {
        swprintf(target, sizeof target / sizeof *target,
                 L"%ls\\%ls (%d ms tolerance) %d", parent, base, tolerance, copy++);
    }
    if (!delete_tree(target)) {
        fail(L"Could not replace the existing report folder:\n%ls", target);
        MessageBoxW(NULL, failure, L"Reanalyze report", MB_ICONERROR | MB_OK);
        return 1;
    }
    if (!WideCharToMultiByte(CP_UTF8, 0, target, -1, target_utf8, sizeof target_utf8, NULL,
                             NULL)) {
        MessageBoxW(NULL, L"Could not convert the new report folder path.", L"Reanalyze report",
                    MB_ICONERROR | MB_OK);
        return 1;
    }
    statusWindow = show_status(instance);
    int ok = replay_recording(source, target, target_utf8, instance_name, member, track,
                              new_title, stems, tolerance, start_ms);
    if (statusWindow) DestroyWindow(statusWindow);
    statusWindow = statusText = NULL;
    if (!ok) {
        MessageBoxW(NULL, failure[0] ? failure : L"Could not reanalyze the recording.",
                    L"Reanalyze report", MB_ICONERROR | MB_OK);
        return 1;
    }
    wchar_t done[2300];
    swprintf(done, sizeof done / sizeof *done,
             L"Wrote the new report:\n%ls\n\nOpen report.html in that folder.", target);
    MessageBoxW(NULL, done, L"Reanalyze report", MB_ICONINFORMATION | MB_OK);
    return 0;
}
