#if !defined(_WIN64)
#error "restless_virtuoso is a 64-bit Windows program"
#endif

#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>
#include <shellapi.h>

#include <ctype.h>
#include <fcntl.h>
#include <float.h>
#include <io.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "asio_abi.h"
#include "dsp.h"
#include "report.h"
#include "rating_grid.h"
#include "vst_abi.h"
#include "../analysis/crossfade.h"
#include "../analysis/selfsimilarity/selfsimilarity.h"
#define DR_WAV_IMPLEMENTATION
#include "../analysis/dr_wav.h"
#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"
#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"
#include "stb_vorbis.c"

#define MAX_SELECTED 32
#define QUEUE_FILES 1024
#define MAX_METERS 4
#define MIDI_QUEUE 1024
#define DEFAULT_DRIVER "Focusrite USB ASIO"
#define TASTE_START 1
#define TASTE_GATE 0.001f
#define NOISE_FLOOR 0.001f

typedef struct {
    const char *driver, *in, *out, *midiIn, *midiOut;
    char instrument[MAX_PATH], samplesPath[MAX_PATH], vstsPath[MAX_PATH];
    int rate, buffer, synth, list, inputChannel, samplesRatio, randomScale, pitchBend, archive, reports;
} Options;

typedef struct {
    IASIO *asio;
    char driverName[64];
    int32_t inCount, outCount;
    ASIOSampleRate rate;
    int32_t bufferSize;
    int32_t latencyIn, latencyOut;
    int postOutput;

    int nIn, nOut;
    int inCh[MAX_SELECTED], outCh[MAX_SELECTED];
    SampleFormat inFormat[MAX_SELECTED], outFormat[MAX_SELECTED];
    ASIOBufferInfo bufferInfo[MAX_SELECTED * 2];
    float *inputFloats, *fileFloats, *synthFloats, *mixFloats;

    HMIDIIN midiIn;
    HMIDIOUT midiOut;
    int midiInIndex, midiOutIndex;
    int midiChannel, midiStream, pitchBend;
    int synthEnabled, samplesSound, samplesRatio, soundNumber;
    int buffersCreated, started;

    volatile LONG quit, reset;
    volatile float volume, peak[MAX_SELECTED];
    int lineWidth;
} Monitor;

static Monitor g;
static ASIOCallbacks callbacks;

static FILE *errorLog;
static char logPath[MAX_PATH + 64];
static int crucibleWorker;

static void recycle_file(const char *path)
{
    char from[MAX_PATH + 66] = {0};
    snprintf(from, sizeof from, "%s", path);

    SHFILEOPSTRUCTA operation;
    memset(&operation, 0, sizeof operation);
    operation.wFunc = FO_DELETE;
    operation.pFrom = from;
    operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    SHFileOperationA(&operation);
}

static void recycle_old_logs(const char *folder, const char *stem)
{
    char pattern[MAX_PATH + 16];
    snprintf(pattern, sizeof pattern, "%s%s*.log", folder, stem);

    WIN32_FIND_DATAA entry;
    HANDLE find = FindFirstFileA(pattern, &entry);
    if (find == INVALID_HANDLE_VALUE) return;

    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER cutoff;
    cutoff.LowPart = now.dwLowDateTime;
    cutoff.HighPart = now.dwHighDateTime;
    cutoff.QuadPart -= 7ULL * 24 * 60 * 60 * 10000000;

    do {
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        ULARGE_INTEGER written;
        written.LowPart = entry.ftLastWriteTime.dwLowDateTime;
        written.HighPart = entry.ftLastWriteTime.dwHighDateTime;
        if (written.QuadPart >= cutoff.QuadPart) continue;

        char path[MAX_PATH + 64];
        snprintf(path, sizeof path, "%s%s", folder, entry.cFileName);
        recycle_file(path);
    } while (FindNextFileA(find, &entry));
    FindClose(find);
}

static int module_folder(char *folder, size_t size)
{
    char module[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, module, MAX_PATH);
    if (!length || length >= MAX_PATH) return -1;

    char *slash = strrchr(module, '\\');
    if (!slash) return -1;

    size_t folderLength = (size_t)(slash - module) + 1;
    if (folderLength >= size) return -1;
    memcpy(folder, module, folderLength);
    folder[folderLength] = 0;
    return 0;
}

static void open_error_log(void)
{
    char module[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, module, MAX_PATH);
    if (!length || length >= MAX_PATH) return;

    char *stem = strrchr(module, '\\');
    stem = stem ? stem + 1 : module;
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    const char *logStem = crucibleWorker ? "crucible" : stem;

    char folder[MAX_PATH + 8];
    char base[MAX_PATH];
    if (module_folder(base, sizeof base) != 0) return;
    snprintf(folder, sizeof folder, "%s[logs]\\", base);
    CreateDirectoryA(folder, NULL);

    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    recycle_old_logs(folder, logStem);
    if (SUCCEEDED(com)) CoUninitialize();

    SYSTEMTIME now;
    GetLocalTime(&now);

    for (int attempt = 1; attempt < 100; attempt++) {
        char suffix[8] = "";
        if (attempt > 1) snprintf(suffix, sizeof suffix, "-%d", attempt);
        snprintf(logPath, sizeof logPath, "%s%s-%04d-%02d-%02d_%02d-%02d-%02d%s.log",
                 folder, logStem, now.wYear, now.wMonth, now.wDay,
                 now.wHour, now.wMinute, now.wSecond, suffix);
        if (GetFileAttributesA(logPath) == INVALID_FILE_ATTRIBUTES) break;
    }

    errorLog = fopen(logPath, "w");
    if (errorLog) {
        fprintf(errorLog, "--- %s run ---\n", logStem);
        fflush(errorLog);
    }
}

/* The console keeps its own streams: stdout and stderr are handed to the plugins so that
   everything they print can be read back into the log. */
static FILE *consoleOut, *consoleErr;
static double vst_log_time(void);

/* Lines come from any thread, and the reports are written on all of them at once. */
static SRWLOCK logLock = SRWLOCK_INIT;

void log_error(const char *format, ...)
{
    va_list args;

    AcquireSRWLockExclusive(&logLock);
    va_start(args, format);
    vfprintf(consoleErr, format, args);
    va_end(args);

    if (!errorLog) open_error_log();
    if (errorLog) {
        va_start(args, format);
        vfprintf(errorLog, format, args);
        va_end(args);
        fflush(errorLog);
    }
    ReleaseSRWLockExclusive(&logLock);
}

void log_trace(const char *format, ...)
{
    va_list args;

    AcquireSRWLockExclusive(&logLock);
    if (!errorLog) open_error_log();
    if (errorLog) {
        va_start(args, format);
        vfprintf(errorLog, format, args);
        va_end(args);
        fflush(errorLog);
    }
    ReleaseSRWLockExclusive(&logLock);
}

static void append_log_line(const char *text)
{
    if (!logPath[0]) return;

    HANDLE file = CreateFileA(logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;

    DWORD written;
    WriteFile(file, text, (DWORD)strlen(text), &written, NULL);
    CloseHandle(file);
}

typedef struct {
    HANDLE pipe, console;
    const char *label;
} Capture;

/* Plugins print through this process's stdout and stderr, which are pipes while the
   program runs, so their lines reach the log in the same timestamped shape as the host
   trace lines. Each line is echoed to the console it came from. */
static DWORD WINAPI capture_console(void *parameter)
{
    Capture *capture = parameter;
    char chunk[512], line[1024];
    size_t length = 0;
    DWORD read, written;

    while (ReadFile(capture->pipe, chunk, sizeof chunk, &read, NULL) && read) {
        if (capture->console) WriteFile(capture->console, chunk, read, &written, NULL);
        for (DWORD i = 0; i < read; i++) {
            if (chunk[i] != '\n') {
                if (length < sizeof line - 1) line[length++] = chunk[i];
                continue;
            }
            if (length && line[length - 1] == '\r') length--;
            line[length] = 0;
            log_trace("[%9.3f] %s %s\n", vst_log_time(), capture->label, line);
            length = 0;
        }
    }
    return 0;
}

/* OutputDebugString writes to a shared buffer instead of a handle, so that buffer is
   watched for this process's own messages. A debugger owns it when one is attached. */
static DWORD WINAPI capture_debug(void *unused)
{
    (void)unused;
    if (IsDebuggerPresent()) return 0;

    HANDLE section = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096,
                                        "DBWIN_BUFFER");
    if (!section) return 0;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(section);
        return 0;
    }

    void *messages = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 4096);
    HANDLE ready = CreateEventA(NULL, FALSE, FALSE, "DBWIN_BUFFER_READY");
    HANDLE arrived = CreateEventA(NULL, FALSE, FALSE, "DBWIN_DATA_READY");
    if (messages && ready && arrived) {
        SetEvent(ready);
        while (WaitForSingleObject(arrived, INFINITE) == WAIT_OBJECT_0) {
            if (*(DWORD *)messages == GetCurrentProcessId()) {
                char text[4096];
                const char *message = (const char *)messages + sizeof(DWORD);
                size_t length = strnlen(message, sizeof text - 1);
                memcpy(text, message, length);
                text[length] = 0;
                while (length && (text[length - 1] == '\n' || text[length - 1] == '\r'))
                    text[--length] = 0;
                log_trace("[%9.3f] plugin debug: %s\n", vst_log_time(), text);
            }
            SetEvent(ready);
        }
    }
    if (arrived) CloseHandle(arrived);
    if (ready) CloseHandle(ready);
    if (messages) UnmapViewOfFile(messages);
    CloseHandle(section);
    return 0;
}

/* Runs before any plugin is loaded: what a plugin prints is only reachable through the
   process's console handles or the debug buffer, and both are taken over this early. */
static void capture_plugins(void)
{
    static Capture captures[2];
    static const char *labels[] = {"plugin out:", "plugin err:"};
    static const DWORD streams[] = {STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    static const int fds[] = {1, 2};
    HANDLE consoles[] = {GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE)};

    int out = _dup(1), err = _dup(2);
    if (out >= 0) consoleOut = _fdopen(out, "w");
    if (err >= 0) consoleErr = _fdopen(err, "w");
    if (consoleOut) setvbuf(consoleOut, NULL, _IONBF, 0);
    if (consoleErr) setvbuf(consoleErr, NULL, _IONBF, 0);

    for (int i = 0; i < 2; i++) {
        HANDLE read, write;
        if (!CreatePipe(&read, &write, NULL, 4096)) continue;
        SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
        int fd = _open_osfhandle((intptr_t)write, _O_WRONLY);
        if (fd < 0) {
            CloseHandle(read);
            continue;
        }
        _dup2(fd, fds[i]);
        SetStdHandle(streams[i], write);
        setvbuf(i ? stderr : stdout, NULL, _IOLBF, 0);

        captures[i].pipe = read;
        captures[i].console = consoles[i];
        captures[i].label = labels[i];
        CloseHandle(CreateThread(NULL, 0, capture_console, &captures[i], 0, NULL));
    }

    CloseHandle(CreateThread(NULL, 0, capture_debug, NULL, 0, NULL));

    if (!consoleOut) consoleOut = stdout;
    if (!consoleErr) consoleErr = stderr;
}

static volatile LONG initReturned;

static DWORD WINAPI init_watchdog(void *unused)
{
    (void)unused;
    Sleep(10000);
    if (!InterlockedCompareExchange(&initReturned, 1, 1))
        append_log_line("ASIOInit still running after 10 seconds\n");
    return 0;
}

static LONG WINAPI crash_handler(EXCEPTION_POINTERS *info)
{
    const void *address = info->ExceptionRecord->ExceptionAddress;
    HMODULE module = NULL;
    char modulePath[MAX_PATH] = "unknown module";
    char message[512];

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)address, &module))
        GetModuleFileNameA(module, modulePath, MAX_PATH);

    snprintf(message, sizeof message, "unhandled exception 0x%08lx at %p (%s+0x%lx)\n",
             (unsigned long)info->ExceptionRecord->ExceptionCode, address, modulePath,
             module ? (unsigned long)((ULONG_PTR)address - (ULONG_PTR)module) : 0);
    append_log_line(message);
    return EXCEPTION_EXECUTE_HANDLER;
}

static volatile uint32_t midiHead, midiTail;
static uint32_t midiQueue[MIDI_QUEUE];

typedef struct {
    const char *name, *pitches;
} Scale;

#define SCALE_NAME 32

static const Scale scales[] = {
    {"major (Ionian)", "C D E F G A B"},
    {"Dorian", "C D Eb F G A Bb"},
    {"Phrygian", "C Db Eb F G Ab Bb"},
    {"Lydian", "C D E F# G A B"},
    {"Mixolydian", "C D E F G A Bb"},
    {"natural minor (Aeolian)", "C D Eb F G Ab Bb"},
    {"Locrian", "C Db Eb F Gb Ab Bb"},
    {"harmonic minor", "C D Eb F G Ab B"},
    {"Locrian natural 6", "C Db Eb F Gb A Bb"},
    {"Ionian sharp 5", "C D E F G# A B"},
    {"Dorian sharp 4", "C D Eb F# G A Bb"},
    {"Phrygian dominant", "C Db E F G Ab Bb"},
    {"Lydian sharp 2", "C D# E F# G A B"},
    {"ultralocrian", "C Db Eb Fb Gb Ab A"},
    {"melodic minor", "C D Eb F G A B"},
    {"Dorian flat 2", "C Db Eb F G A Bb"},
    {"Lydian augmented", "C D E F# G# A B"},
    {"Lydian dominant", "C D E F# G A Bb"},
    {"Mixolydian flat 6", "C D E F G# A Bb"},
    {"Locrian natural 2", "C D Eb F Gb Ab Bb"},
    {"altered", "C Db Eb Fb Gb Ab Bb"},
    {"major pentatonic", "C D E G A"},
    {"minor pentatonic", "C Eb F G Bb"},
    {"suspended pentatonic", "C D F G Bb"},
    {"blues", "C Eb F Gb G Bb"},
    {"major blues", "C D Eb E G A"},
    {"major hexatonic", "C D E F G A"},
    {"whole tone", "C D E F# G# Bb"},
    {"diminished", "C D Eb F Gb Ab A B"},
    {"dominant diminished", "C Db Eb E F# G A Bb"},
    {"harmonic major", "C D E F G Ab B"},
    {"double harmonic", "C Db E F G Ab B"},
    {"Hungarian minor", "C D Eb F# G Ab B"},
    {"Neapolitan minor", "C Db Eb F G Ab B"},
    {"Neapolitan major", "C Db Eb F G A B"},
    {"enigmatic", "C Db E F# G# Bb B"},
};

static unsigned scaleMask;
static int scaleFollow;
static LONG scaleSeen;

/* "C#", "Bb" and the like, as a pitch class. */
static int pitch_class(const char *name)
{
    static const int semitones[] = {9, 11, 0, 2, 4, 5, 7};

    if (*name < 'A' || *name > 'G') return -1;

    int pitch = semitones[*name - 'A'];
    while (name[1] == '#' || name[1] == 'b') pitch += *++name == '#' ? 1 : -1;
    return (pitch % 12 + 12) % 12;
}

static unsigned scale_mask(const char *pitches)
{
    unsigned mask = 0;

    for (const char *c = pitches; *c; c++)
        if (*c >= 'A' && *c <= 'G') {
            mask |= 1u << pitch_class(c);
            while (c[1] == '#' || c[1] == 'b') c++;
        }
    return mask;
}

/* The scales are listed on C, so a root turns one into its key. */
static unsigned scale_root_mask(unsigned mask, int root)
{
    return root ? ((mask << root) | (mask >> (12 - root))) & 0xfff : mask;
}

static const char *pitch_name(int pitch)
{
    static const char *names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    return names[pitch % 12];
}

static void scale_notes(char *out, size_t size, int root)
{
    size_t at = 0;

    for (int i = 0; i < 12; i++) {
        int pitch = (root + i) % 12;
        if (!(scaleMask >> pitch & 1)) continue;

        int length = snprintf(out + at, size - at, "%s%s", at ? " " : "", pitch_name(pitch));
        if (length < 0 || (size_t)length >= size - at) break;
        at += (size_t)length;
    }
    out[at] = 0;
}

static int scale_note(int note)
{
    for (int pitch = note; pitch >= 0; pitch--)
        if (scaleMask >> (pitch % 12) & 1) return pitch;
    for (int pitch = note; pitch < 128; pitch++)
        if (scaleMask >> (pitch % 12) & 1) return pitch;
    return note;
}

#define VST_MAX_PLUGINS 1024
#define VST_MAX_EVENTS 256
#define VST_MAX_OUTPUTS 32

typedef struct {
    int32_t numEvents;
    intptr_t reserved;
    VstEvent *events[VST_MAX_EVENTS];
    VstMidiEvent midi[VST_MAX_EVENTS];
} MidiEventList;

static MidiEventList midiEvents;
static AEffect *vstEffect;
static volatile LONG vstChanging, vstProcessedWhileChanging;

#define VST_NAME 128
#define VST_MAX_OCTAVE 6

typedef struct {
    char name[VST_NAME];
    int presets, low, high;
} VstStats;

static VstStats vstStats[VST_MAX_PLUGINS];
static int vstStatsCount, vstRangeLow, vstRangeHigh = 127, vstOctave;

static int vst_note(int note)
{
    int span = vstRangeHigh - vstRangeLow + 1;
    note += vstOctave * 12;
    return vstRangeLow + ((note - vstRangeLow) % span + span) % span;
}

static void queue_midi_event(uint32_t message)
{
    if (midiEvents.numEvents == VST_MAX_EVENTS) return;

    VstMidiEvent *event = &midiEvents.midi[midiEvents.numEvents];
    memset(event, 0, sizeof *event);
    event->type = kVstMidiType;
    event->byteSize = sizeof *event;
    event->midiData[0] = (char)(message & 0xff);
    event->midiData[1] = (char)(message >> 8 & 0xff);
    event->midiData[2] = (char)(message >> 16 & 0xff);
    midiEvents.events[midiEvents.numEvents++] = (VstEvent *)event;
}

static void trigger_drum(int note);

static const char *asio_error_text(ASIOError error)
{
    switch (error) {
    case ASE_OK: return "ok";
    case ASE_NotPresent: return "not present";
    case ASE_HWMalfunction: return "hardware malfunction";
    case ASE_InvalidParameter: return "invalid parameter";
    case ASE_InvalidMode: return "invalid mode";
    case ASE_SPNotAdvancing: return "sample position not advancing";
    case ASE_NoClock: return "no clock";
    case ASE_NoMemory: return "out of memory";
    default: return "unknown error";
    }
}

static void log_line(const char *format, ...)
{
    va_list args;
    fputc('\n', consoleOut);
    va_start(args, format);
    vfprintf(consoleOut, format, args);
    va_end(args);
    fputc('\n', consoleOut);
    g.lineWidth = 0;
}

/* Single producer (WinMM callback thread), single consumer (ASIO thread).
   x64's memory model keeps the plain volatile indices ordered. */
static void midi_push(uint32_t message)
{
    uint32_t head = midiHead;
    if (head - midiTail >= MIDI_QUEUE) return;
    midiQueue[head % MIDI_QUEUE] = message;
    midiHead = head + 1;
}

static int midi_pop(uint32_t *message)
{
    uint32_t tail = midiTail;
    if (tail == midiHead) return 0;
    *message = midiQueue[tail % MIDI_QUEUE];
    midiTail = tail + 1;
    return 1;
}

static void drain_midi(void)
{
    uint32_t message;
    midiEvents.numEvents = 0;
    while (midi_pop(&message)) {
        int status = (int)(message & 0xf0);
        int note = (int)(message >> 8) & 0x7f;
        int velocity = (int)(message >> 16) & 0x7f;
        if (status == 0x90 && velocity > 0) {
            synth_note_on(note, velocity / 127.0f);
            if (g.samplesSound) trigger_drum(note);
        } else if (status == 0x80 || status == 0x90) {
            synth_note_off(note);
        }
        if (!g.samplesSound && vstEffect && status < 0xf0) {
            if (status == 0x80 || status == 0x90 || status == 0xa0)
                message = (message & 0xffff00ffu) | (uint32_t)vst_note(note) << 8;
            queue_midi_event(message);
        }
    }
}

typedef struct {
    float *samples;
    drwav_uint64 frames, position;
    unsigned channels, rate;
    double fraction;
    volatile LONG muted;     /* an instrument instance is playing the stem's sound */
} Track;

static wchar_t *long_path(const wchar_t *path)
{
    if (!wcsncmp(path, L"\\\\?\\", 4)) {
        size_t size = (wcslen(path) + 1) * sizeof(wchar_t);
        wchar_t *copy = malloc(size);
        if (copy) memcpy(copy, path, size);
        return copy;
    }

    wchar_t full[32768];
    size_t length = wcslen(path);
    int drive = length >= 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
    int unc = length >= 2 && path[0] == L'\\' && path[1] == L'\\';
    const wchar_t *source = path;

    if (!drive && !unc) {
        DWORD result = GetFullPathNameW(path, 32768, full, NULL);
        if (!result || result >= 32768) return NULL;
        source = full;
        unc = full[0] == L'\\' && full[1] == L'\\';
    }

    length = wcslen(source);
    wchar_t *result = malloc((length + (unc ? 7 : 5)) * sizeof(wchar_t));
    if (!result) return NULL;
    if (unc) swprintf(result, length + 7, L"\\\\?\\UNC\\%ls", source + 2);
    else swprintf(result, length + 5, L"\\\\?\\%ls", source);
    for (wchar_t *character = result; *character; character++)
        if (*character == L'/') *character = L'\\';
    return result;
}

static wchar_t *widen(const char *text)
{
    int length = MultiByteToWideChar(CP_ACP, 0, text, -1, NULL, 0);
    if (length <= 0) return NULL;
    wchar_t *wide = malloc((size_t)length * sizeof(wchar_t));
    if (wide) MultiByteToWideChar(CP_ACP, 0, text, -1, wide, length);
    return wide;
}

static int is_folder_w(const wchar_t *path)
{
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static void print_wide_path(const wchar_t *path)
{
    if (!wcsncmp(path, L"\\\\?\\UNC\\", 8)) fprintf(consoleOut, "\\\\%ls", path + 8);
    else fprintf(consoleOut, "%ls", path + (wcsncmp(path, L"\\\\?\\", 4) ? 0 : 4));
}

static int playlistMode, instrumentMode;
static volatile LONG playlistRefresh;
#define STEM_NAME 160
#define MIX_BLOCK 4096

static wchar_t *stemFiles[QUEUE_FILES];
static ULONGLONG stemWritten[QUEUE_FILES];

static double playlist_length(void);
static double loop_length(void);
static double loop_start(void);
static void loop_bounds(double *start, double *end);
static void log_playlist(const char *event, double position);
static int sound_mode(int number);
static int stem_muted(const wchar_t *file);
static const char *instrumentName;
static wchar_t *audioFiles[QUEUE_FILES];
static int audioFileCount;
static const wchar_t *playlistFolder;
static int songReady, songLive, songExport = 1;
static double songLoop[2];
static int songLoopSet;
static LONG songLoopSeen;
static Track *stems;
static int stemCount;

static int compare_names(const void *a, const void *b)
{
    return _wcsicmp(*(const wchar_t *const *)a, *(const wchar_t *const *)b);
}

static const wchar_t *const audioExtensions[] = {
    L".wav", L".wave", L".aif", L".aiff", L".flac", L".mp3", L".ogg", L".oga"
};

static int is_audio_name(const wchar_t *name)
{
    const wchar_t *dot = wcsrchr(name, L'.');
    if (!dot) return 0;
    for (size_t i = 0; i < sizeof audioExtensions / sizeof *audioExtensions; i++)
        if (!_wcsicmp(dot, audioExtensions[i])) return 1;
    return 0;
}

static ULONGLONG written_time(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &data)) return 0;

    ULARGE_INTEGER value;
    value.LowPart = data.ftLastWriteTime.dwLowDateTime;
    value.HighPart = data.ftLastWriteTime.dwHighDateTime;
    return value.QuadPart;
}

static int scan_audio_files(const wchar_t *folder)
{
    size_t folderLength = wcslen(folder);
    wchar_t *pattern = malloc((folderLength + 3) * sizeof(wchar_t));
    if (!pattern) return -1;
    swprintf(pattern, folderLength + 3, L"%ls\\*", folder);

    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find == INVALID_HANDLE_VALUE) return -1;

    do {
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || audioFileCount == QUEUE_FILES) continue;
        if (!is_audio_name(entry.cFileName)) continue;

        size_t nameLength = wcslen(entry.cFileName);
        wchar_t *file = malloc((folderLength + nameLength + 2) * sizeof(wchar_t));
        if (!file) continue;
        swprintf(file, folderLength + nameLength + 2, L"%ls\\%ls", folder, entry.cFileName);
        audioFiles[audioFileCount++] = file;
    } while (FindNextFileW(find, &entry));
    FindClose(find);

    qsort(audioFiles, (size_t)audioFileCount, sizeof audioFiles[0], compare_names);
    return audioFileCount;
}

static float *allocate_samples(drwav_uint64 frames, unsigned channels)
{
    return frames ? malloc((size_t)(frames * channels) * sizeof(float)) : NULL;
}

typedef float *(*Decoder)(const wchar_t *path, unsigned *channels, unsigned *rate, drwav_uint64 *frames);

static uint32_t read_uint(const unsigned char *bytes, unsigned count, int littleEndian)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < count; i++)
        value |= (uint32_t)bytes[i] << (8 * (littleEndian ? i : count - 1 - i));
    return value;
}

static uint64_t read_uint64(const unsigned char *bytes, int littleEndian)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; i++)
        value |= (uint64_t)bytes[i] << (8 * (littleEndian ? i : 7 - i));
    return value;
}

static double extended_rate(const unsigned char *bytes)
{
    int exponent = (bytes[0] & 0x7f) << 8 | bytes[1];
    if (!exponent) return 0;
    double value = ldexp((double)read_uint64(bytes + 2, 0), exponent - 16383 - 63);
    return bytes[0] & 0x80 ? -value : value;
}

/* AIFF and AIFF-C store their samples big-endian in the SSND chunk, with 80-bit
   extended sample rates and a compression type that only AIFF-C files carry. */

static float *decode_aiff(const wchar_t *path, unsigned *channels, unsigned *rate, drwav_uint64 *frames)
{
    FILE *file = _wfopen(path, L"rb");
    if (!file) return NULL;

    unsigned char header[12], chunk[8];
    if (fread(header, 1, sizeof header, file) != sizeof header || memcmp(header, "FORM", 4)) {
        fclose(file);
        return NULL;
    }

    unsigned bits = 0;
    uint32_t compression = 0;
    drwav_uint64 total = 0;
    long soundStart = -1, soundBytes = 0;

    for (;;) {
        if (fread(chunk, 1, sizeof chunk, file) != sizeof chunk) break;
        uint32_t size = read_uint(chunk + 4, 4, 0);
        long body = ftell(file);
        if (!memcmp(chunk, "COMM", 4) && size >= 18) {
            unsigned char comm[22];
            size_t wanted = size < sizeof comm ? size : sizeof comm;
            if (fread(comm, 1, wanted, file) != wanted) break;
            *channels = read_uint(comm, 2, 0);
            total = read_uint(comm + 2, 4, 0);
            bits = read_uint(comm + 6, 2, 0);
            *rate = (unsigned)(extended_rate(comm + 8) + 0.5);
            if (wanted == sizeof comm) compression = read_uint(comm + 18, 4, 0);
        } else if (!memcmp(chunk, "SSND", 4) && size >= 8) {
            unsigned char sound[8];
            if (fread(sound, 1, sizeof sound, file) != sizeof sound) break;
            uint32_t offset = read_uint(sound, 4, 0);
            soundStart = body + 8 + (long)offset;
            soundBytes = (long)size - 8 - (long)offset;
            break;
        }
        if (fseek(file, body + (long)size + (size & 1), SEEK_SET)) break;
    }

    int littleEndian = compression == 0x736f7774;    /* 'sowt' */
    int floating = compression == 0x666c3332 || compression == 0x464c3332 ||
                   compression == 0x666c3634 || compression == 0x464c3634;  /* 'fl32' 'FL32' 'fl64' 'FL64' */
    int pcm = !compression || compression == 0x4e4f4e45 || littleEndian ||
              compression == 0x696e3234 || compression == 0x696e3332;      /* 'NONE' 'in24' 'in32' */
    unsigned width = (bits + 7) / 8;

    if (!*channels || !*rate || !total || !width || (!pcm && !floating) || soundStart < 0) {
        fclose(file);
        return NULL;
    }

    drwav_uint64 available = (drwav_uint64)(soundBytes / (long)(width * *channels));
    if (total > available) total = available;

    float *samples = allocate_samples(total, *channels);
    unsigned char *buffer = samples ? malloc(16384 * *channels * width) : NULL;
    if (!buffer || fseek(file, soundStart, SEEK_SET)) {
        free(samples);
        free(buffer);
        fclose(file);
        return NULL;
    }

    drwav_uint64 done = 0;
    while (done < total) {
        drwav_uint64 want = total - done < 16384 ? total - done : 16384;
        size_t got = fread(buffer, width * *channels, (size_t)want, file);
        if (!got) break;
        for (size_t frame = 0; frame < got; frame++) {
            for (unsigned channel = 0; channel < *channels; channel++) {
                const unsigned char *sample = buffer + (frame * *channels + channel) * width;
                float value;
                if (floating && width == 4) {
                    uint32_t raw = read_uint(sample, 4, littleEndian);
                    memcpy(&value, &raw, 4);
                } else if (floating) {
                    uint64_t raw = read_uint64(sample, littleEndian);
                    double wide;
                    memcpy(&wide, &raw, 8);
                    value = (float)wide;
                } else
                    value = (float)((int32_t)(read_uint(sample, width, littleEndian) << (32 - bits)) >> (32 - bits)) /
                            (float)(1u << (bits - 1));
                samples[(done + frame) * *channels + channel] = value;
            }
        }
        done += got;
    }

    free(buffer);
    fclose(file);
    *frames = done;
    return samples;
}

static float *decode_wav(const wchar_t *path, unsigned *channels, unsigned *rate, drwav_uint64 *frames)
{
    drwav wav;
    if (!drwav_init_file_w(&wav, path, NULL)) return NULL;
    *channels = wav.channels;
    *rate = wav.sampleRate;
    float *samples = allocate_samples(wav.totalPCMFrameCount, *channels);
    if (samples) *frames = drwav_read_pcm_frames_f32(&wav, wav.totalPCMFrameCount, samples);
    drwav_uninit(&wav);
    return samples;
}

static float *decode_flac(const wchar_t *path, unsigned *channels, unsigned *rate, drwav_uint64 *frames)
{
    drflac *flac = drflac_open_file_w(path, NULL);
    if (!flac) return NULL;
    *channels = flac->channels;
    *rate = flac->sampleRate;
    float *samples = allocate_samples(flac->totalPCMFrameCount, *channels);
    if (samples) *frames = drflac_read_pcm_frames_f32(flac, flac->totalPCMFrameCount, samples);
    drflac_close(flac);
    return samples;
}

static float *decode_mp3(const wchar_t *path, unsigned *channels, unsigned *rate, drwav_uint64 *frames)
{
    drmp3 mp3;
    if (!drmp3_init_file_w(&mp3, path, NULL)) return NULL;
    *channels = mp3.channels;
    *rate = mp3.sampleRate;
    drwav_uint64 total = drmp3_get_pcm_frame_count(&mp3);
    float *samples = allocate_samples(total, *channels);
    if (samples) *frames = drmp3_read_pcm_frames_f32(&mp3, total, samples);
    drmp3_uninit(&mp3);
    return samples;
}

static float *decode_vorbis(const wchar_t *path, unsigned *channels, unsigned *rate, drwav_uint64 *frames)
{
    FILE *file = _wfopen(path, L"rb");
    if (!file) return NULL;
    int error = 0;
    stb_vorbis *vorbis = stb_vorbis_open_file(file, 1, &error, NULL);
    if (!vorbis) {
        fclose(file);
        return NULL;
    }
    stb_vorbis_info info = stb_vorbis_get_info(vorbis);
    *channels = (unsigned)info.channels;
    *rate = info.sample_rate;
    drwav_uint64 total = (drwav_uint64)stb_vorbis_stream_length_in_samples(vorbis);
    float *samples = allocate_samples(total, *channels);
    if (samples)
        *frames = (drwav_uint64)stb_vorbis_get_samples_float_interleaved(vorbis, info.channels, samples, (int)(total * *channels));
    stb_vorbis_close(vorbis);
    return samples;
}

static int decode_track(Track *track, const wchar_t *path)
{
    unsigned char magic[12];
    size_t read = 0;
    FILE *file = _wfopen(path, L"rb");
    if (file) {
        read = fread(magic, 1, sizeof magic, file);
        fclose(file);
    }

    Decoder decode = decode_wav;
    if (read == sizeof magic) {
        if (!memcmp(magic, "FORM", 4) && (!memcmp(magic + 8, "AIFF", 4) || !memcmp(magic + 8, "AIFC", 4)))
            decode = decode_aiff;
        else if (!memcmp(magic, "fLaC", 4)) decode = decode_flac;
        else if (!memcmp(magic, "OggS", 4)) decode = decode_vorbis;
        else if (!memcmp(magic, "ID3", 3) || (magic[0] == 0xff && (magic[1] & 0xe0) == 0xe0)) decode = decode_mp3;
    }

    unsigned channels = 0, rate = 0;
    drwav_uint64 frames = 0;
    float *samples = decode(path, &channels, &rate, &frames);
    if (!samples || !channels || !rate || !frames) {
        free(samples);
        log_error("Could not decode '%ls'.\n", path);
        return -1;
    }

    memset(track, 0, sizeof *track);
    track->samples = samples;
    track->frames = frames;
    track->channels = channels;
    track->rate = rate;
    return 0;
}

/* The bar's position is a free count while its total is the pass's length, so a loop
   that outlives the total names the stem still playing past the end. */
static void log_playlist(const char *event, double position)
{
    log_trace("%s: %.3fs of %.3fs, %d stems\n", event, position, loop_length(), stemCount);

    for (int i = 0; i < stemCount; i++) {
        const Track *track = &stems[i];
        double seconds = track->rate ? (double)track->frames / (double)track->rate : 0.0;
        log_trace("  %ls: %.3fs long, at %.3fs%s\n",
                  stemFiles[i] ? stemFiles[i] : L"(gone)", seconds,
                  track->rate ? (double)track->position / (double)track->rate : 0.0,
                  track->muted ? ", muted" : "");
    }
}

static void archive_stems(const wchar_t *folder);
static void stamp_project(const wchar_t *inside);
static int merge_collisions(const wchar_t *folder);

static int start_playlist_w(const wchar_t *folder, int archive)
{
    wchar_t *path = long_path(folder);
    if (!path) {
        log_error("Could not resolve the folder path.\n");
        return -1;
    }
    if (archive) archive_stems(path);
    merge_collisions(path);
    if (scan_audio_files(path) <= 0) {
        log_error("Could not find any audio files in '%ls'.\n", path);
        free(path);
        return -1;
    }
    playlistFolder = path;

    stems = calloc(QUEUE_FILES, sizeof *stems);
    if (!stems) {
        log_error("Out of memory for %d audio files.\n", audioFileCount);
        return -1;
    }

    for (int i = 0; i < audioFileCount; i++)
        if (decode_track(&stems[stemCount], audioFiles[i]) == 0) {
            stemWritten[stemCount] = written_time(audioFiles[i]);
            stemFiles[stemCount++] = audioFiles[i];
        }

    if (!stemCount) {
        log_error("Every audio file in the folder failed to decode.\n");
        return -1;
    }
    log_playlist("playlist loaded", 0.0);
    return 0;
}

static int start_playlist(const char *folder, int archive)
{
    wchar_t *path = widen(folder);
    if (!path) {
        log_error("Could not convert the folder path.\n");
        return -1;
    }
    int result = start_playlist_w(path, archive);
    free(path);
    return result;
}

static float track_sample_at(const Track *track, int output, drwav_uint64 position, double fraction)
{
    if (!track->samples || position >= track->frames || track->muted) return 0.0f;

    size_t channel = (size_t)output % track->channels;
    drwav_uint64 next = position + 1 < track->frames ? position + 1 : position;
    const float *a = track->samples + (size_t)position * track->channels + channel;
    const float *b = track->samples + (size_t)next * track->channels + channel;
    return *a + (*b - *a) * (float)fraction;
}

static float track_sample(const Track *track, int output)
{
    return track_sample_at(track, output, track->position, track->fraction);
}

static float track_sample_at_time(const Track *track, int output, double songTime)
{
    if (!track->samples || !track->rate || songTime < 0.0) return 0.0f;
    double at = songTime * (double)track->rate;
    if (at >= (double)track->frames) return 0.0f;
    drwav_uint64 position = (drwav_uint64)at;
    return track_sample_at(track, output, position, at - (double)position);
}

/* Loop cues travel through one shared section: the stems instance stamps its audio
   frame clock at the loop point and bumps the sequence, every other instance polls it. */

typedef struct {
    volatile LONG seq;
    volatile LONGLONG clock, loopFrame;
    volatile LONG rate;
    DWORD pid;
    wchar_t folder[1024];
    wchar_t stems[1024];
    volatile LONG stems_count;
    volatile LONG generation;
    volatile LONG closing, recording, looped;
    volatile double length, start;
    volatile LONG song_seq;
    volatile double song_loop_from, song_loop_to, song_origin;
    volatile LONG scale_seq, scale_mask, scale_root;
    char scale_name[SCALE_NAME];
} LoopCue;

static HANDLE cueMapping;
static LoopCue *cue;

/* This instance's audio clock: the frames its ASIO callback has processed. */
static ULONGLONG audioFrames;
static volatile LONGLONG audioClock;

/* Loop starts on the rating stream's audio clock, queued by the audio thread. */
typedef struct {
    LONGLONG frame;
    LONG seq;
} LoopMark;
#define LOOP_MARK_MAX 256
static LoopMark loopMarks[LOOP_MARK_MAX];
static volatile LONG loopMarkHead, loopMarkTail, loopMarkLock;
static LONGLONG ratingFeedTotal;
static volatile LONG ratingCueSeen;

static void push_loop_mark(LONG seq, LONGLONG frame)
{
    while (InterlockedCompareExchange(&loopMarkLock, 1, 0)) YieldProcessor();
    if (loopMarkTail - loopMarkHead < LOOP_MARK_MAX) {
        LoopMark *mark = &loopMarks[loopMarkTail % LOOP_MARK_MAX];
        mark->frame = frame;
        mark->seq = seq;
        MemoryBarrier();
        loopMarkTail = loopMarkTail + 1;
    }
    InterlockedExchange(&loopMarkLock, 0);
}

/* How many frames ago the source looped, on this instance's audio clock. */
static LONGLONG cue_back_frames(void)
{
    LONG rate = cue->rate > 0 ? cue->rate : (LONG)g.rate;
    LONGLONG elapsed = cue->clock > cue->loopFrame ? cue->clock - cue->loopFrame : 0;

    if (rate <= 0 || g.rate <= 0) return 0;
    return (LONGLONG)llround((double)elapsed * (double)g.rate / (double)rate);
}

typedef struct TakeChunk {
    struct TakeChunk *next;
    size_t frames;
    float *samples;
} TakeChunk;

typedef struct {
    ULONGLONG frame;
    int number;
    const char *mode;
} SoundMark;

typedef struct {
    int active, wavOpen;
    unsigned rate;
    TakeChunk *first, *cursor;
    TakeChunk *volatile last;
    drwav wav;
    drwav_int16 *block;
    wchar_t passesPath[1100], soundsPath[1100], wavPath[1100];
    drwav_uint64 frames;
    ULONGLONG origin;
    SYSTEMTIME at;
    wchar_t folder[1024];
    HANDLE palette;
    LONG seen;
    double *passMs;
    int passCount, passCapacity;
    SoundMark *soundMarks;
    int soundCount, soundCapacity;
} Take;

static Take take;
static int read_song_loop(const wchar_t *folder, double loop[2]);

/* The segment in play, seconds: the rating thread reads it from the group song's lag
   curve, and the loop waits for a bar line of it. */
static double loopSegment;

static void open_cue(void)
{
    if (cueMapping) return;
    cueMapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(LoopCue),
                                    "Local\\RestlessVirtuosoLoopCue5");
    cue = cueMapping ? MapViewOfFile(cueMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LoopCue)) : NULL;
    if (cue) take.seen = InterlockedCompareExchange(&cue->seq, 0, 0);
}

static void send_loop_start(ULONGLONG frame)
{
    open_cue();
    if (!cue) return;

    cue->rate = (LONG)g.rate;
    cue->clock = (LONGLONG)frame;
    cue->loopFrame = (LONGLONG)frame;
    cue->length = loop_length();
    cue->start = loop_start();
    cue->looped = songLoopSet;
    take.seen = InterlockedIncrement(&cue->seq);
}

/* A take before the origin moves the song's loop and origin; the running stems
   instance takes them on so its next save and its later cues stay aligned. */
static void publish_song_loop(const wchar_t *stems, double shift)
{
    open_cue();
    if (!cue || !cue->pid || _wcsicmp(cue->stems, stems)) return;

    cue->song_loop_from = songLoop[0];
    cue->song_loop_to = songLoop[1];
    cue->song_origin = shift;
    cue->start += shift;
    MemoryBarrier();
    InterlockedIncrement(&cue->song_seq);
}

static void publish_palette(const wchar_t *stems)
{
    open_cue();
    if (!cue) return;

    size_t length = wcslen(stems);
    while (length > 3 && (stems[length - 1] == L'\\' || stems[length - 1] == L'/')) length--;
    if (length >= sizeof cue->stems / sizeof *cue->stems) return;

    size_t folder = length;
    while (folder > 3 && stems[folder - 1] != L'\\') folder--;
    if (stems[folder - 1] != L'\\' || folder + 12 > sizeof cue->folder / sizeof *cue->folder) return;

    wmemcpy(cue->stems, stems, length);
    cue->stems[length] = 0;
    wmemcpy(cue->folder, stems, folder);
    wcscpy(cue->folder + folder, L"[palettes]\\");
    cue->stems_count = stemCount;
    cue->generation = 0;
    cue->song_seq = 0;
    songLoopSeen = 0;
    cue->closing = 0;
    cue->recording = 0;
    cue->looped = songLoopSet;
    cue->length = loop_length();
    cue->start = loop_start();
    cue->clock = 0;
    cue->loopFrame = 0;
    cue->rate = 0;
    cue->pid = GetCurrentProcessId();
}

static void add_pass(double milliseconds)
{
    if (take.passCount == take.passCapacity) {
        int capacity = take.passCapacity ? take.passCapacity * 2 : 64;
        double *grown = realloc(take.passMs, (size_t)capacity * sizeof *grown);
        if (!grown) return;
        take.passMs = grown;
        take.passCapacity = capacity;
    }
    take.passMs[take.passCount++] = milliseconds;
}

static void add_sound_mark(int number, ULONGLONG frame)
{
    if (!number) return;

    if (take.soundCount == take.soundCapacity) {
        int capacity = take.soundCapacity ? take.soundCapacity * 2 : 16;
        SoundMark *grown = realloc(take.soundMarks, (size_t)capacity * sizeof *grown);
        if (!grown) return;
        take.soundMarks = grown;
        take.soundCapacity = capacity;
    }
    take.soundMarks[take.soundCount].frame = frame;
    take.soundMarks[take.soundCount].number = number;
    take.soundMarks[take.soundCount++].mode = g.samplesSound ? "samples" : "synth";
}

static void check_loop_cue(void)
{
    open_cue();
    if (!cue) return;

    LONG seen = InterlockedCompareExchange(&cue->seq, 0, 0);
    if (seen != take.seen) {
        if (InterlockedCompareExchange(&cue->seq, 0, 0) != seen) return;
        take.seen = seen;
        LONGLONG back = cue_back_frames();
        ULONGLONG eventFrame = (LONGLONG)audioFrames >= back ? audioFrames - (ULONGLONG)back : 0;

        if (!take.passCount) {
            take.origin = eventFrame;
            take.rate = (unsigned)g.rate;
            GetLocalTime(&take.at);
            wcsncpy(take.folder, cue->folder, 1023);
            take.folder[1023] = 0;
            if (take.palette) CloseHandle(take.palette);
            take.palette = cue->pid ? OpenProcess(SYNCHRONIZE, FALSE, cue->pid) : NULL;
        }

        double ms = take.rate ? (double)((LONGLONG)eventFrame - (LONGLONG)take.origin) * 1000.0 /
                                (double)take.rate : 0.0;
        add_pass(ms);
        take.active = take.rate > 0;
    }

    LONG seq = InterlockedCompareExchange(&cue->seq, 0, 0);
    if (seq != ratingCueSeen && cue->rate > 0) {
        LONGLONG back = cue_back_frames();
        if (InterlockedCompareExchange(&cue->seq, 0, 0) == seq) {
            ratingCueSeen = seq;
            if (seq != 0) push_loop_mark(seq, ratingFeedTotal - back);
        }
    }
}

static void take_join(void)
{
    if (playlistMode || take.active || !cue || !cue->pid || !cue->folder[0] || !cue->rate) return;

    HANDLE palette = OpenProcess(SYNCHRONIZE, FALSE, cue->pid);
    if (!palette || WaitForSingleObject(palette, 0) == WAIT_OBJECT_0) {
        if (palette) CloseHandle(palette);
        return;
    }

    LONGLONG elapsed = cue->clock > cue->loopFrame ? cue->clock - cue->loopFrame : 0;

    take.active = 1;
    take.rate = (unsigned)g.rate;
    take.palette = palette;
    take.origin = (ULONGLONG)audioClock;
    GetLocalTime(&take.at);
    wcsncpy(take.folder, cue->folder, 1023);
    take.folder[1023] = 0;
    add_pass(-(double)elapsed * 1000.0 / (double)cue->rate);
}

static void clear_loop_cue(void)
{
    if (!playlistMode || !cue || cue->pid != GetCurrentProcessId()) return;

    cue->pid = 0;
    cue->clock = 0;
    cue->loopFrame = 0;
    cue->rate = 0;
    cue->stems_count = 0;
    cue->generation = 0;
    cue->song_seq = 0;
    cue->song_origin = 0.0;
    cue->closing = 0;
    cue->recording = 0;
    cue->looped = 0;
    cue->length = 0.0;
    cue->start = 0.0;
    cue->folder[0] = 0;
    cue->stems[0] = 0;
}

/* The session's scale is the first one drawn by an instance that follows one, and a
   song's saved scale takes over when a stems instance loads that song. */
static void publish_scale(unsigned mask, int root, const char *name)
{
    open_cue();
    if (!cue || (cue->scale_mask == (LONG)mask && cue->scale_root == root && !strcmp(cue->scale_name, name)))
        return;

    cue->scale_root = root;
    cue->scale_mask = (LONG)mask;
    snprintf(cue->scale_name, sizeof cue->scale_name, "%s", name);
    InterlockedIncrement(&cue->scale_seq);
}

#define TAKE_CHUNK (1u << 20)

static void take_buffer(int frames)
{
    if (!take.active) return;
    if (take.last && take.last->frames + (size_t)frames <= TAKE_CHUNK) return;

    TakeChunk *chunk = malloc(sizeof *chunk);
    float *samples = malloc((size_t)TAKE_CHUNK * sizeof *samples);
    if (!chunk || !samples) {
        free(chunk);
        free(samples);
        take.active = 0;
        return;
    }

    chunk->next = NULL;
    chunk->frames = 0;
    chunk->samples = samples;
    if (take.last) take.last->next = chunk;
    else take.first = chunk;
    take.last = chunk;
}

static void take_mix(const float *samples, int frames)
{
    float *chunk = take.last->samples;
    for (int i = 0; i < frames; i++)
        chunk[take.last->frames + (size_t)i] += samples[i] / (float)g.nOut;
}

/* The take is streamed to the file from the main loop, which only ever writes
   chunks the ASIO thread has finished filling, so closing stays quick. */

static void take_open(void)
{
    if (!take.active || take.wavOpen || !take.frames || !take.folder[0]) return;

    CreateDirectoryW(take.folder, NULL);

    SYSTEMTIME at = take.at;
    wchar_t stamp[40], suffix[8] = L"", wavPath[1100];
    swprintf(stamp, 40, L"%04d-%02d-%02d-%02d-%02d-%02d",
             at.wYear, at.wMonth, at.wDay, at.wHour, at.wMinute, at.wSecond);
    for (int attempt = 1; attempt < 100; attempt++) {
        if (attempt > 1) swprintf(suffix, 8, L"-%d", attempt);
        swprintf(wavPath, 1100, L"%lspalette_%ls%ls.wav", take.folder, stamp, suffix);
        if (GetFileAttributesW(wavPath) == INVALID_FILE_ATTRIBUTES) break;
    }
    swprintf(take.passesPath, 1100, L"%lspasses_%ls%ls.txt", take.folder, stamp, suffix);
    swprintf(take.soundsPath, 1100, L"%lssounds_%ls%ls.txt", take.folder, stamp, suffix);

    drwav_data_format format;
    memset(&format, 0, sizeof format);
    format.container = drwav_container_riff;
    format.format = DR_WAVE_FORMAT_PCM;
    format.channels = 1;
    format.sampleRate = take.rate;
    format.bitsPerSample = 16;

    take.block = malloc((size_t)TAKE_CHUNK * sizeof *take.block);
    if (!take.block) {
        log_error("Out of memory for the take buffer.\n");
        take.active = 0;
        return;
    }
    if (!drwav_init_file_write_w(&take.wav, wavPath, &format, NULL)) {
        log_error("Could not write '%ls'.\n", wavPath);
        take.active = 0;
        return;
    }

    take.cursor = take.first;
    take.wavOpen = 1;
    swprintf(take.wavPath, 1100, L"%ls", wavPath);
    log_trace("recording to %ls\n", wavPath);
}

static void take_flush(void)
{
    if (!take.wavOpen) return;
    while (take.cursor != take.last) {
        drwav_f32_to_s16(take.block, take.cursor->samples, take.cursor->frames);
        drwav_write_pcm_frames(&take.wav, take.cursor->frames, take.block);
        take.cursor = take.cursor->next;
    }
}

static void take_finish(void)
{
    if (take.wavOpen) {
        take_flush();
        drwav_f32_to_s16(take.block, take.cursor->samples, take.cursor->frames);
        drwav_write_pcm_frames(&take.wav, take.cursor->frames, take.block);
        drwav_uninit(&take.wav);

        FILE *file = _wfopen(take.passesPath, L"w");
        if (!file) log_error("Could not write '%ls'.\n", take.passesPath);
        else {
            double loop[2];
            int hasLoop = read_song_loop(take.folder, loop);
            char loopText[32] = "1.";
            if (hasLoop && loop[0] * 1000.0 != 0.0)
                snprintf(loopText, sizeof loopText, "%.6f", loop[0] * 1000.0);
            for (int i = 0; i < take.passCount; i++)
                fprintf(file, "%d, %.6f %s;\n", i, take.passMs[i], loopText);
            fclose(file);
            log_trace("wrote %ls\n", take.passesPath);
        }

        FILE *sounds = _wfopen(take.soundsPath, L"w");
        if (!sounds) log_error("Could not write '%ls'.\n", take.soundsPath);
        else {
            if (!take.soundCount) {
                if (g.driverName[0]) fprintf(sounds, "0, 0.000000 %d %s;\n", g.inCh[0] + 1, g.driverName);
                else fputs("0, 0.000000 audio;\n", sounds);
            }
            else {
                unsigned rate = take.rate ? take.rate : (unsigned)g.rate;
                for (int i = 0; i < take.soundCount; i++)
                    fprintf(sounds, "%d, %.6f %d %s;\n", i,
                            rate ? (double)((LONGLONG)take.soundMarks[i].frame -
                                            (LONGLONG)take.origin) * 1000.0 / (double)rate : 0.0,
                            take.soundMarks[i].number, take.soundMarks[i].mode);
            }
            fclose(sounds);
            log_trace("wrote %ls\n", take.soundsPath);
        }
        stamp_project(take.folder);
    }

    free(take.block);
    take.block = NULL;
    for (TakeChunk *chunk = take.first; chunk;) {
        TakeChunk *next = chunk->next;
        free(chunk->samples);
        free(chunk);
        chunk = next;
    }
    free(take.passMs);
    take.passMs = NULL;
    take.passCapacity = 0;
    take.soundCount = 0;
    if (instrumentMode && g.soundNumber) add_sound_mark(g.soundNumber, (ULONGLONG)audioClock);
    take.first = take.last = take.cursor = NULL;
    take.frames = 0;
    take.passCount = 0;
    take.rate = 0;
    take.wavOpen = 0;
    take.active = 0;
    take.folder[0] = 0;
    if (take.palette) CloseHandle(take.palette);
    take.palette = NULL;
}

/* Every instance scores the audio it plays by its own repetition. One member is this
   instance's own take and one is every class/sound its stems collide into. Every
   member is its own solo group: its own accumulated flux history, its own lag curve
   histogram and segment, its own rating and patterns. The stems are also summed into a
   song stream whose lag curve gives the song segment and the curve a stems report
   shows; there is no group accumulated history. */

#define RATING_PROJECTS L"D:\\[Library]\\[Audio]\\[Works]\\[Projects]"

enum { GROUP_SOLO, GROUP_RECITATION, GROUP_JAMMING };

static void sound_name(char *out, size_t size);
static void console_line(const char *text);
static void report_name_utf8(char *out, size_t size);

typedef struct {
    const Track *track;      /* a stem the member plays */
    drwav_uint64 at;         /* where its last block ended on the track */
} RatingStem;

typedef struct {
    RatingStem *stems;       /* the stems of one class/sound: two that collide are one */
    int stemCount, stemAlloc;
    wchar_t sound[STEM_NAME]; /* the class/sound the member is, and its page's name */
    float *block;            /* the member's audio: every one of its stems summed */
    float *audio;            /* the same audio as it played, for its report's recording */
    TransientAnalyzer *analyzer; /* this member's peaks, scored against its own history */
    long long pushed;
    double start;            /* where its take begins in the session, for the contest */
    RatingPeak *marks;       /* every peak it scored, for the span readings */
    int markCount, markAlloc;
    RatingReading reading;
    int rate, step;
    int member, key, report; /* the module's slot, the member's own key, and its page */
    Pattern pattern;
} RatingCopy;

typedef struct CrucibleTake {
    struct CrucibleTake *next;
    TakeChunk *first;
    drwav_uint64 frames, offset;
    unsigned rate;
    PatternSpan pattern;
    wchar_t base[160], name[256], stems[1024];
    wchar_t key[1200];
    char report[1024];
    int shared, looped;
    double loopLength, loopStart;
} CrucibleTake;

#define CRUCIBLE_MAGIC 0x43525543u

typedef struct {
    uint32_t magic, reserved;
    drwav_uint64 frames, offset;
    unsigned rate;
    int shared, looped;
    double loopLength, loopStart;
    PatternSpan pattern;
    wchar_t base[160], name[256], stems[1024];
    char report[1024];
} CrucibleWire;

static SelfSimilarity *ratingModule;
static TransientAnalyzer *ratingSolo;        /* the instrument's own take */
static long long ratingSoloAt;
static RatingPeak *ratingOwnMarks;
static int ratingOwnMarkCount, ratingOwnMarkAlloc;
static volatile double ratingSegment, ratingValue;
static RatingCopy *ratingCopies;
static int ratingCopyCount, ratingCopyAlloc, ratingCopyKey;
static int ratingOwn = -1;
static Pattern ratingOwnPattern;
/* The song whose members these are: another one starts them over. */
static int ratingGroupMode = -1;
static wchar_t ratingGroupFolder[1024];
static Track *ratingStems;
static wchar_t *ratingStemFiles[QUEUE_FILES];
static ULONGLONG ratingStemWritten[QUEUE_FILES];
static wchar_t ratingStemsFolder[1024];
static int ratingStemCount;

static HANDLE crucibleThread, crucibleWake;
static volatile LONG crucibleQuit;
static CRITICAL_SECTION crucibleLock, crucibleSayLock;
static CrucibleTake *crucibleHead, *crucibleTail;
static int crucibleCount;
static HANDLE ratingThread, ratingWake, spawnedStems;
static volatile LONG ratingQuit;
static CRITICAL_SECTION ratingLock;
static CRITICAL_SECTION ratingModuleLock;
/* A stem's audio, which the playlist replaces at a loop point while the rating
   thread holds the same stem to read it. */
static CRITICAL_SECTION stemLock;
static void recording_start(double at);
static void recording_trim(double keep);
static void recording_discard(void);
static void recording_finish(const PatternSpan *pattern);
static void free_take(TakeChunk *first);
static void crucible_process(CrucibleTake *job);
static void stem_scan_clear(void);
static const wchar_t *rating_track_file(const Track *track);
static int stems_collide(const wchar_t *a, const wchar_t *b);
static void stem_sound(const wchar_t *path, wchar_t *out, size_t size);
static void save_song(void);
static void load_song(void);

/* The transcript: every pattern that entered the song, with the sound it entered as
   and its start and end in song milliseconds on one pass. Every instance shares the
   one list, so a contest and the stems reports see an entry as soon as it is
   written, and song.json keeps it for the next run. */
#define TRANSCRIPT_MAX 4096

typedef struct {
    wchar_t sound[STEM_NAME];   /* the stem name the take entered as */
    double from, to;            /* song position, ms from the song's origin */
} TranscriptEntry;

typedef struct {
    volatile LONG lock;
    volatile LONG version;
    volatile LONG count;
    TranscriptEntry entries[TRANSCRIPT_MAX];
} TranscriptList;

static HANDLE transcriptMapping;
static TranscriptList *transcriptList;

static void open_transcript(void)
{
    if (transcriptMapping) return;
    transcriptMapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                           sizeof(TranscriptList),
                                           "Local\\RestlessVirtuosoTranscript1");
    transcriptList = transcriptMapping
        ? MapViewOfFile(transcriptMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TranscriptList))
        : NULL;
}

static void transcript_lock(void)
{
    open_transcript();
    if (transcriptList)
        while (InterlockedCompareExchange(&transcriptList->lock, 1, 0)) Sleep(0);
}

static void transcript_unlock(void)
{
    if (transcriptList) InterlockedExchange(&transcriptList->lock, 0);
}

static void transcript_add(const wchar_t *sound, double from, double to)
{
    open_transcript();
    if (!transcriptList) return;

    transcript_lock();
    LONG count = transcriptList->count;
    if (count < TRANSCRIPT_MAX) {
        TranscriptEntry *entry = &transcriptList->entries[count];

        wcsncpy(entry->sound, sound, STEM_NAME - 1);
        entry->sound[STEM_NAME - 1] = 0;
        entry->from = from;
        entry->to = to;
        MemoryBarrier();
        transcriptList->count = count + 1;
        InterlockedIncrement(&transcriptList->version);
    }
    transcript_unlock();
}

/* Removes the colliding entries over a span, trimming or splitting the ones it only
   partly covers. An entering pattern adds itself over the span; a cleared span adds
   nothing, so colliding entries never overlap. */
static void transcript_rewrite(const wchar_t *sound, double from, double to, int add)
{
    open_transcript();
    if (!transcriptList) return;

    TranscriptEntry *out = malloc(TRANSCRIPT_MAX * sizeof *out);
    if (!out) return;

    transcript_lock();
    LONG count = transcriptList->count;
    LONG keep = 0;

    for (LONG i = 0; i < count; i++) {
        TranscriptEntry entry = transcriptList->entries[i];

        if (!entry.sound[0] || !stems_collide(sound, entry.sound) ||
            !(entry.from < to && from < entry.to)) {
            if (keep < TRANSCRIPT_MAX) out[keep++] = entry;
            continue;
        }
        if (entry.from < from && keep < TRANSCRIPT_MAX) {
            out[keep] = entry;
            out[keep].to = from;
            keep++;
        }
        if (entry.to > to && keep < TRANSCRIPT_MAX) {
            out[keep] = entry;
            out[keep].from = to;
            keep++;
        }
    }
    if (add && keep < TRANSCRIPT_MAX) {
        TranscriptEntry *entry = &out[keep];

        wcsncpy(entry->sound, sound, STEM_NAME - 1);
        entry->sound[STEM_NAME - 1] = 0;
        entry->from = from;
        entry->to = to;
        keep++;
    }
    memcpy(transcriptList->entries, out, (size_t)keep * sizeof *out);
    MemoryBarrier();
    transcriptList->count = keep;
    InterlockedIncrement(&transcriptList->version);
    transcript_unlock();
    free(out);
}

/* Aligning the stems to an earlier origin takes the same silence off the front of
   every pattern the transcript already holds. */
static void transcript_shift(double ms)
{
    if (ms == 0.0) return;
    open_transcript();
    if (!transcriptList) return;

    transcript_lock();
    LONG count = transcriptList->count;
    for (LONG i = 0; i < count; i++) {
        transcriptList->entries[i].from += ms;
        transcriptList->entries[i].to += ms;
    }
    InterlockedIncrement(&transcriptList->version);
    transcript_unlock();
}

static void transcript_clear(void)
{
    open_transcript();
    if (!transcriptList) return;

    transcript_lock();
    transcriptList->count = 0;
    InterlockedIncrement(&transcriptList->version);
    transcript_unlock();
}

static float *ratingFeed;
/* How much audio the feed holds, which is its own count: the rating is not a count
   of frames and must not be mixed with it. */
static int ratingFeedSize, ratingHead, ratingTail, ratingFeedCount;
static int ratingSound, ratingStarted;

static volatile LONG ratingRequest, ratingReset, ratingFinish;
/* The cue sequence the grid was last anchored on, which changes at every loop point. */
static LONG ratingSeq;
/* This tick's cue change is a loop return, not the first cue that anchors the song. */
static int ratingLoopMark;
/* Milliseconds from the loop point to the tick that saw it. */
static double ratingLoopAgo;
/* Frames the rating stream has consumed since the feed began, and the feed frame of
   the latest loop start. */
static ULONGLONG ratingConsumedFrames;
static LONGLONG ratingLoopStart;
static int ratingHasLoopStart;
/* Seconds into the pass of the rating stream's current frame. */
static double ratingElapsed;
static int ratingRequestMode;
static wchar_t ratingRequestFolder[1024];
static int ratingRequestedMode = -1, ratingRequestedStems, ratingRequestedGeneration;
static wchar_t ratingRequestedFolder[1024];
static Report *ratingReport;
static int ratingReports = 1;            /* --no-reports leaves out the reports */

typedef struct {
    volatile LONG active;
    unsigned rate;
    TakeChunk *first, *last;
    drwav_uint64 frames, offset, head;
    double anchor;           /* analyzer ms of the first frame held */
    int number, jamming;
    char sound[96];
} Recording;

static Recording recording;
static CRITICAL_SECTION recordingLock;

static void rating_audio(const float *samples, int frames)
{
    if (!ratingFeed) return;

    int pushed = 0;

    EnterCriticalSection(&ratingLock);
    for (int i = 0; i < frames; i++) {
        if (ratingFeedCount == ratingFeedSize) {
            int grown = ratingFeedSize ? ratingFeedSize * 2 : 4096;
            float *bigger = malloc((size_t)grown * sizeof *bigger);

            if (!bigger) break;
            for (int j = 0; j < ratingFeedCount; j++)
                bigger[j] = ratingFeed[(ratingTail + j) % ratingFeedSize];
            free(ratingFeed);
            ratingFeed = bigger;
            ratingFeedSize = grown;
            ratingTail = 0;
            ratingHead = ratingFeedCount;
        }
        ratingFeed[ratingHead] = samples[i];
        ratingHead = (ratingHead + 1) % ratingFeedSize;
        ratingFeedCount++;
        pushed++;
    }
    ratingFeedTotal += pushed;
    LeaveCriticalSection(&ratingLock);
    SetEvent(ratingWake);
}

static int rating_take(float *out, int wanted)
{
    int taken = 0;

    EnterCriticalSection(&ratingLock);
    while (taken < wanted && ratingFeedCount > 0) {
        out[taken++] = ratingFeed[ratingTail];
        ratingTail = (ratingTail + 1) % ratingFeedSize;
        ratingFeedCount--;
        ratingConsumedFrames++;
    }
    LeaveCriticalSection(&ratingLock);
    return taken;
}

/* Every member of the last group goes; the report keeps the pages it wrote. */
static void rating_forget(void)
{
    if (ratingModule) ss_song_reset(ratingModule);
    for (int i = 0; i < ratingCopyCount; i++) {
        if (ratingCopies[i].member >= 0) ss_free(ratingModule, ratingCopies[i].member);
        analyzer_destroy(ratingCopies[i].analyzer);
        free(ratingCopies[i].stems);
        free(ratingCopies[i].block);
        free(ratingCopies[i].audio);
        free(ratingCopies[i].marks);
    }
    ratingCopyCount = 0;
}

static void rating_drop(void)
{
    rating_forget();
    ratingCopyAlloc = 0;
    free(ratingCopies);
    ratingCopies = NULL;
    if (ratingModule) ss_destroy(ratingModule);
    ratingModule = NULL;
    analyzer_destroy(ratingSolo);
    ratingSolo = NULL;
    ratingSoloAt = 0;
    free(ratingOwnMarks);
    ratingOwnMarks = NULL;
    ratingOwnMarkCount = ratingOwnMarkAlloc = 0;
    ratingOwn = -1;
    memset(&ratingOwnPattern, 0, sizeof ratingOwnPattern);

    for (int i = 0; i < ratingStemCount; i++) {
        free(ratingStems[i].samples);
        free(ratingStemFiles[i]);
    }
    free(ratingStems);
    ratingStems = NULL;
    ratingStemCount = 0;
    ratingStemsFolder[0] = 0;
    ratingGroupMode = -1;
    stem_scan_clear();

    EnterCriticalSection(&ratingLock);
    ratingFeedCount = ratingHead = ratingTail = 0;
    ratingConsumedFrames = 0;
    ratingFeedTotal = 0;
    while (InterlockedCompareExchange(&loopMarkLock, 1, 0)) YieldProcessor();
    loopMarkHead = loopMarkTail = 0;
    InterlockedExchange(&loopMarkLock, 0);
    LeaveCriticalSection(&ratingLock);
    ratingHasLoopStart = 0;
    ratingLoopStart = 0;
    ratingElapsed = 0.0;
}

/* A stem joins the member whose stems it collides with, or starts one: two stems of
   one class/sound are one member, so every take of one device plays as the one member
   and its takes are one recording. Each member is its own solo group. A member stays
   for the session once it exists. */
static int rating_add(const Track *track, const wchar_t *file)
{
    wchar_t sound[STEM_NAME];
    RatingCopy *copy = NULL;

    if (!track || !track->samples || !track->frames || !track->rate || !file) return 0;
    stem_sound(file, sound, STEM_NAME);

    /* A member whose stems have all left keeps its page and its recording, so its
       class/sound rejoins it rather than starting another. */
    for (int i = 0; i < ratingCopyCount && !copy; i++)
        if (stems_collide(ratingCopies[i].sound, sound)) copy = &ratingCopies[i];

    if (!copy) {
        if (ratingCopyCount == ratingCopyAlloc) {
            int grown = ratingCopyAlloc ? ratingCopyAlloc * 2 : 8;
            RatingCopy *bigger = realloc(ratingCopies, (size_t)grown * sizeof *bigger);
            if (!bigger) return 0;
            ratingCopies = bigger;
            ratingCopyAlloc = grown;
        }

        copy = &ratingCopies[ratingCopyCount];
        memset(copy, 0, sizeof *copy);
        copy->rate = (int)track->rate;
        copy->step = copy->rate / 10;
        if (copy->step < 1) copy->step = 1;
        copy->key = ++ratingCopyKey;
        copy->report = -1;
        copy->start = ratingCopyCount
            ? (double)ratingCopies[0].pushed * 1000.0 / (double)ratingCopies[0].rate : 0.0;
        wcsncpy(copy->sound, sound, STEM_NAME);
        copy->sound[STEM_NAME - 1] = 0;
        copy->block = malloc((size_t)copy->step * sizeof *copy->block);
        copy->audio = malloc((size_t)copy->step * 4 * sizeof *copy->audio);
        copy->stems = malloc(2 * sizeof *copy->stems);
        copy->member = ss_add(ratingModule);
        copy->analyzer = analyzer_create(1.0, NULL, NULL, NULL, NULL, RATING_WINDOW_MS,
                                         RATING_BANDS);
        if (copy->analyzer) analyzer_set_sample_rate(copy->analyzer, copy->rate);
        if (!copy->block || !copy->audio || !copy->stems || !copy->analyzer || copy->member < 0) {
            if (copy->member >= 0) ss_free(ratingModule, copy->member);
            analyzer_destroy(copy->analyzer);
            free(copy->block);
            free(copy->audio);
            free(copy->stems);
            return 0;
        }
        copy->stemAlloc = 2;
        ratingCopyCount++;
    } else if (copy->report < 0 && wcslen(sound) < wcslen(copy->sound)) {
        /* The take that carries no number for a repeated file names the member. */
        wcsncpy(copy->sound, sound, STEM_NAME);
        copy->sound[STEM_NAME - 1] = 0;
    }

    for (int s = 0; s < copy->stemCount; s++)
        if (copy->stems[s].track == track) return 1;

    if (copy->stemCount == copy->stemAlloc) {
        int grown = copy->stemAlloc * 2;
        RatingStem *bigger = realloc(copy->stems, (size_t)grown * sizeof *bigger);
        if (!bigger) return 0;
        copy->stems = bigger;
        copy->stemAlloc = grown;
    }

    copy->stems[copy->stemCount].track = track;
    copy->stems[copy->stemCount].at = 0;
    copy->stemCount++;
    log_trace("member %ls takes up %ls\n", copy->sound, file);
    return 1;
}

/* The folder's stems are decoded once and kept, so a rescan only adds, drops or
   re-reads the files that actually changed and the copies holding the rest keep
   their places in the group. */
static void rating_load(const wchar_t *folder)
{
    if (wcscmp(folder, ratingStemsFolder)) {
        for (int i = 0; i < ratingStemCount; i++) {
            free(ratingStems[i].samples);
            free(ratingStemFiles[i]);
        }
        if (ratingStems) memset(ratingStems, 0, (size_t)ratingStemCount * sizeof *ratingStems);
        ratingStemCount = 0;
        wcsncpy(ratingStemsFolder, folder, 1023);
        ratingStemsFolder[1023] = 0;
    }
    if (!ratingStems && !(ratingStems = calloc(QUEUE_FILES, sizeof *ratingStems))) return;

    wchar_t *path = long_path(folder);
    if (!path) return;

    size_t length = wcslen(path);
    wchar_t *pattern = malloc((length + 3) * sizeof *pattern);
    if (!pattern) {
        free(path);
        return;
    }

    char seen[QUEUE_FILES] = {0};
    WIN32_FIND_DATAW entry;
    swprintf(pattern, length + 3, L"%ls\\*", path);
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_audio_name(entry.cFileName)) continue;

            size_t nameLength = wcslen(entry.cFileName);
            wchar_t *file = malloc((length + nameLength + 2) * sizeof *file);
            if (!file) continue;
            swprintf(file, length + nameLength + 2, L"%ls\\%ls", path, entry.cFileName);

            int slot = -1;
            for (int i = 0; i < ratingStemCount && slot < 0; i++)
                if (ratingStemFiles[i] && !_wcsicmp(ratingStemFiles[i], file)) slot = i;

            ULONGLONG written = written_time(file);
            if (slot >= 0 && written && written == ratingStemWritten[slot]) {
                seen[slot] = 1;
                free(file);
                continue;
            }

            if (slot < 0)
                for (int i = 0; i < ratingStemCount && slot < 0; i++)
                    if (!ratingStemFiles[i]) slot = i;
            if (slot < 0) {
                if (ratingStemCount == QUEUE_FILES) {
                    free(file);
                    continue;
                }
                slot = ratingStemCount++;
            } else {
                free(ratingStemFiles[slot]);
                ratingStemFiles[slot] = NULL;
                free(ratingStems[slot].samples);
                memset(&ratingStems[slot], 0, sizeof *ratingStems);
            }

            if (decode_track(&ratingStems[slot], file) != 0) {
                free(file);
                continue;
            }
            ratingStemFiles[slot] = file;
            ratingStemWritten[slot] = written;
            seen[slot] = 1;
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }
    free(path);

    for (int i = 0; i < ratingStemCount; i++)
        if (ratingStemFiles[i] && !seen[i]) {
            free(ratingStemFiles[i]);
            ratingStemFiles[i] = NULL;
            free(ratingStems[i].samples);
            memset(&ratingStems[i], 0, sizeof *ratingStems);
        }
}

/* Members join and leave the group without a rebuild: their places in the module and
   the decoded stems outlive them. */
static void rating_sync(int mode, const wchar_t *folder)
{
    if (mode == GROUP_JAMMING && folder[0]) rating_load(folder);

    /* Another folder is another song's group: the last one's members go, and their
       pages stay in the last song's report. */
    if (mode != ratingGroupMode ||
        (mode == GROUP_JAMMING && wcscmp(folder, ratingGroupFolder))) {
        rating_forget();
        ratingGroupMode = mode;
        wcsncpy(ratingGroupFolder, folder, 1024);
        ratingGroupFolder[1024 - 1] = 0;
    }

    if (mode != GROUP_RECITATION) {
        if (ratingOwn < 0) {
            ratingOwn = ss_add(ratingModule);
            memset(&ratingOwnPattern, 0, sizeof ratingOwnPattern);
        }
        if (!ratingSolo)
            ratingSolo = analyzer_create(1.0, NULL, NULL, NULL, NULL, RATING_WINDOW_MS,
                                         RATING_BANDS);
        if (ratingSolo) analyzer_set_sample_rate(ratingSolo, (int)g.rate);
    } else {
        if (ratingOwn >= 0) {
            ss_free(ratingModule, ratingOwn);
            ratingOwn = -1;
            memset(&ratingOwnPattern, 0, sizeof ratingOwnPattern);
        }
        analyzer_destroy(ratingSolo);
        ratingSolo = NULL;
    }

    const Track *wanted[QUEUE_FILES];
    const wchar_t *files[QUEUE_FILES];
    int count = 0;

    if (mode == GROUP_RECITATION) {
        for (int i = 0; i < stemCount; i++)
            if (stemFiles[i] && stems[i].samples && stems[i].frames) {
                wanted[count] = &stems[i];
                files[count++] = stemFiles[i];
            }
    } else if (mode == GROUP_JAMMING) {
        for (int i = 0; i < ratingStemCount; i++)
            if (ratingStemFiles[i]) {
                wanted[count] = &ratingStems[i];
                files[count++] = ratingStemFiles[i];
            }
    }

    /* A stem the folder has stopped playing leaves its member, and so does one whose
       slot the folder has since given to another sound: the member stays and plays
       silence until its class/sound returns. */
    char used[QUEUE_FILES] = {0};

    for (int i = 0; i < ratingCopyCount; i++) {
        RatingCopy *copy = &ratingCopies[i];

        for (int s = 0; s < copy->stemCount; ) {
            RatingStem *stem = &copy->stems[s];
            const wchar_t *held = rating_track_file(stem->track);
            int match = -1;

            if (held && stems_collide(copy->sound, held))
                for (int j = 0; j < count && match < 0; j++)
                    if (!used[j] && !_wcsicmp(files[j], held)) match = j;
            if (match < 0) {
                copy->stems[s] = copy->stems[--copy->stemCount];
                log_trace("member %ls lets a stem go\n", copy->sound);
                continue;
            }
            used[match] = 1;
            s++;
        }
    }

    for (int j = 0; j < count; j++)
        if (!used[j]) rating_add(wanted[j], files[j]);
}

/* The file a stem is playing, which its member's report shows as the stem it plays. */
static const wchar_t *rating_track_file(const Track *track)
{
    for (int i = 0; i < ratingStemCount; i++)
        if (track == &ratingStems[i] && ratingStemFiles[i]) return ratingStemFiles[i];
    for (int i = 0; i < stemCount; i++)
        if (track == &stems[i] && stemFiles[i]) return stemFiles[i];
    return NULL;
}

/* Reads the audio every stem of the member played since its last block, sums it into
   the member's block, and sets `playing` to the take that sounds now: the stems of
   one member collide, so no two of them sound over the other and their sum is the
   member's own voice. `audio` is the same audio as it played, and its count is
   returned for the report's recording: the block is resampled to the analyzer's own
   step, which would stretch and squeeze the song the report plays back. A member
   whose stems have all left plays silence, so its take runs from when it existed to
   the end of the session. */
static int rating_copy_block(RatingCopy *copy, const wchar_t **playing)
{
    int recorded = 0;

    memset(copy->block, 0, (size_t)copy->step * sizeof *copy->block);
    memset(copy->audio, 0, (size_t)copy->step * 4 * sizeof *copy->audio);
    for (int s = 0; s < copy->stemCount; s++) {
        RatingStem *stem = &copy->stems[s];
        const Track *track = stem->track;
        const wchar_t *file = rating_track_file(track);
        unsigned channels = track->channels;
        drwav_uint64 frames = track->frames, now = track->position, start = stem->at;
        drwav_uint64 span;

        /* The playlist can hand a stem's slot to another sound before the next sync,
           and a member reads only the sound it is. */
        if (!file || !stems_collide(copy->sound, file)) {
            stem->at = now;
            continue;
        }
        if (!frames) continue;
        span = now >= start ? now - start : frames - start + now;

        /* The block holds the audio the stem played since the last one, so the timing
           of this loop cannot leave a seam for the analyzer to hear as a transient.
           A block longer than a pause is cut to the newest step, and no further than
           the stem has played since its loop reset, so nothing is taken twice. */
        if (span > (drwav_uint64)copy->step * 4) {
            span = now < (drwav_uint64)copy->step ? now : (drwav_uint64)copy->step;
            start = now - span;
        }

        /* The recording takes the stem's samples as they played, at the member's
           rate, so a pass of the song lands in it exactly as the song played it. */
        if (span) {
            int length = (int)(span * (drwav_uint64)copy->rate / (drwav_uint64)track->rate);

            if (length > copy->step * 4) length = copy->step * 4;
            for (int i = 0; i < length; i++) {
                drwav_uint64 at = start + (drwav_uint64)i * track->rate / (drwav_uint64)copy->rate;
                size_t index = (size_t)(at % frames) * channels;
                float value = track->samples[index];

                if (channels > 1) value = (value + track->samples[index + 1]) * 0.5f;
                copy->audio[i] += value;
            }
            if (length > recorded) recorded = length;
        }

        /* A stem shorter than the loop has reached the end of its file and plays
           silence until the loop resets, and its member's take holds that silence
           too, so every member's take is as long as the session rather than as long
           as its own files. */
        if (now < frames && span) {
            int sounding = 0;

            for (int i = 0; i < copy->step; i++) {
                drwav_uint64 at = (start + span * (drwav_uint64)i / (drwav_uint64)copy->step) % frames;
                size_t index = (size_t)at * channels;
                float value = track->samples[index];

                if (channels > 1) value = (value + track->samples[index + 1]) * 0.5f;
                if (value != 0.0f) sounding = 1;
                copy->block[i] += value;
            }
            if (sounding && playing && !*playing) *playing = file;
        }
        stem->at = now;
    }
    return recorded;
}

static void report_member_tick(Report *report, int member, const SsReading *reading)
{
    if (report && member >= 0) report_tick(report, member, reading);
}

/* Every peak a member scored, kept for the span readings. */
static void rating_mark(RatingPeak **marks, int *count, int *alloc, const ChunkAnalysisResult *chunk,
                        double offsetMs)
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
        (*marks)[*count].at = offsetMs + peak->time * 1000.0;
        (*marks)[*count].score = peak->total_score;
        (*count)++;
    }
}

/* The recording keeps the active pattern and the open segment, so a take can start on
   the segment's first line once its rating is read at the far line. */
static void rating_patterns(void)
{
    if (!ratingModule || ratingOwn < 0) {
        if (recording.active) recording_discard();
        return;
    }

    if (ratingOwnPattern.hasDone) {
        PatternSpan done = ratingOwnPattern.done;

        ratingOwnPattern.hasDone = 0;
        if (recording.active) recording_finish(&done);
    }
    if (ratingOwnPattern.grid <= 0.0) {
        if (recording.active) recording_discard();
        memset(&ratingOwnPattern, 0, sizeof ratingOwnPattern);
        return;
    }
    if (!recording.active) recording_start(ratingOwnPattern.clock);
    else recording_trim(ratingOwnPattern.active ? ratingOwnPattern.span.from
                                                : ratingOwnPattern.line - ratingOwnPattern.grid);
}

static DWORD WINAPI rating_worker(void *unused)
{
    float *block = NULL, *song = NULL;
    ChunkAnalysisResult *chunk = NULL;
    int rate = 0, step = 0, filled = 0, mode = GROUP_SOLO;
    LONG applied = 0;

    (void)unused;

    for (;;) {
        WaitForSingleObject(ratingWake, 50);
        if (ratingQuit) break;

        LONG request = InterlockedCompareExchange(&ratingRequest, 0, 0);
        LONG reset = InterlockedExchange(&ratingReset, 0);
        LONG finish = InterlockedExchange(&ratingFinish, 0);
        if (request != applied || reset || finish) {
            wchar_t folder[1024];

            EnterCriticalSection(&ratingLock);
            mode = ratingRequestMode;
            wcsncpy(folder, ratingRequestFolder, 1023);
            folder[1023] = 0;
            LeaveCriticalSection(&ratingLock);

            EnterCriticalSection(&stemLock);
            EnterCriticalSection(&ratingModuleLock);
            /* A new sound or the end of jamming clears this instance's own side, so
               the new one starts from silence instead of the sound before it. A sound
               change first finishes the pattern it was cutting, so that take goes on
               to the crucible rather than being dropped, and the new sound starts a
               grid of its own. */
            if (reset || finish) {
                if (ratingOwn >= 0) {
                    ss_free(ratingModule, ratingOwn);
                    ratingOwn = ss_add(ratingModule);
                    if (finish && ratingOwnPattern.active) {
                        pattern_finish(&ratingOwnPattern);
                        report_pattern(ratingReport, report_own(ratingReport),
                                       ratingOwnPattern.done.from, ratingOwnPattern.done.to,
                                       ratingOwnPattern.clock);
                        ratingOwnPattern.fresh = 0;
                        ratingOwnPattern.grid = 0.0;
                    } else memset(&ratingOwnPattern, 0, sizeof ratingOwnPattern);
                }
                /* A new sound is a new take: its peaks and its solo history start over. */
                analyzer_destroy(ratingSolo);
                ratingSolo = NULL;
                ratingSoloAt = 0;
                free(ratingOwnMarks);
                ratingOwnMarks = NULL;
                ratingOwnMarkCount = ratingOwnMarkAlloc = 0;
            }
            rating_sync(mode, folder);
            LeaveCriticalSection(&ratingModuleLock);
            LeaveCriticalSection(&stemLock);
            applied = request;
            filled = 0;
        }

        int current = (int)g.rate;
        if (current != rate || !block) {
            rate = current;
            step = rate / 10;
            if (step < 1) step = 1;
            free(block);
            free(song);
            block = malloc((size_t)step * sizeof *block);
            song = calloc((size_t)step, sizeof *song);
            if (!chunk) chunk = malloc(sizeof *chunk);
            if (!block || !song || !chunk) break;
            filled = 0;
        }

        while (filled < step) {
            int taken = rating_take(block + filled, step - filled);
            if (!taken) break;
            filled += taken;
        }
        if (filled < step) continue;
        filled = 0;

        /* The song in play: this instance's own, or the one it is jamming into. */
        if (ratingReports) {
            char reportName[256] = "";

            if (!playlistMode) report_name_utf8(reportName, sizeof reportName);
            ratingReport = report_session(ratingReport, take.folder, playlistFolder, playlistMode,
                                          playlistMode ? QUEUE_FILES + 1 : 1, rate, reportName);
        }

        EnterCriticalSection(&stemLock);
        EnterCriticalSection(&ratingModuleLock);

        /* Loop points arrive on the same audio clock as the rating stream. */
        int looped = 0;
        ratingLoopMark = 0;
        ratingLoopAgo = 0.0;
        while (InterlockedCompareExchange(&loopMarkLock, 1, 0)) YieldProcessor();
        while (loopMarkHead != loopMarkTail) {
            LoopMark *mark = &loopMarks[loopMarkHead % LOOP_MARK_MAX];
            LONGLONG consumed = (LONGLONG)ratingConsumedFrames;

            if (mark->frame > consumed) break;
            loopMarkHead = loopMarkHead + 1;
            ratingLoopStart = mark->frame;
            ratingHasLoopStart = 1;
            ratingElapsed = rate > 0 ? (double)(consumed - mark->frame) / (double)rate : 0.0;
            if (mark->seq != ratingSeq) {
                ratingLoopMark = ratingSeq != 0;
                ratingLoopAgo = ratingLoopMark && rate > 0
                    ? (double)(consumed - mark->frame) * 1000.0 / (double)rate : 0.0;
                ratingSeq = mark->seq;
                looped = 1;
            }
        }
        InterlockedExchange(&loopMarkLock, 0);
        ratingElapsed = ratingHasLoopStart && rate > 0
            ? (double)((LONGLONG)ratingConsumedFrames - ratingLoopStart) / (double)rate : 0.0;

        /* A jamming instance plays no folder of its own, so the stems it reads are put
           where the song has them rather than where a playlist has them. */
        if (mode == GROUP_JAMMING) {
            double base = cue ? cue->start : 0.0;
            for (int i = 0; i < ratingStemCount; i++)
                if (ratingStemFiles[i] && ratingStems[i].rate)
                    ratingStems[i].position =
                        (drwav_uint64)((base + ratingElapsed) * (double)ratingStems[i].rate);
        }

        if (ratingOwn >= 0) ss_push(ratingModule, ratingOwn, block, step, rate);
        if (ratingCopyCount) memset(song, 0, (size_t)step * sizeof *song);
        for (int i = 0; i < ratingCopyCount; i++) {
            RatingCopy *copy = &ratingCopies[i];
            const wchar_t *playing = NULL;
            const wchar_t *take = NULL;
            int frames = rating_copy_block(copy, &playing);

            if (playing) take = playing;
            else if (copy->stemCount) take = rating_track_file(copy->stems[0].track);
            copy->report = report_copy(ratingReport, copy->key, copy->sound, take);
            /* A member with nothing sounding still holds its place in the session's
               recording, so its take carries the silence the song played. */
            {
                int wrote = frames ? frames : copy->step;
                double audio_end;

                report_take(ratingReport, copy->report, copy->audio, wrote, copy->rate);
                audio_end = report_taken(ratingReport, copy->report);
                ss_push(ratingModule, copy->member, copy->block, copy->step, copy->rate);
                for (int j = 0; j < step; j++)
                    song[j] += copy->block[(size_t)j * copy->step / step];
                if (copy->analyzer && chunk) {
                    int hop = copy->rate / 1000;
                    int block, start;
                    double frame_ms, end, audio_start, at;

                    if (hop < 1) hop = 1;
                    block = (int)(copy->pushed / hop);
                    start = block - RATING_ANALYZER_DELAY;
                    frame_ms = copy->analyzer->frame_duration_ms;
                    end = (double)(start + 100) * frame_ms;
                    audio_start = audio_end - (double)wrote * 1000.0 / (double)copy->rate;
                    at = audio_start + (double)(start + 100 - block) * frame_ms;

                    analyzer_analyze_chunk(copy->analyzer, copy->block, copy->step, copy->rate, 0,
                                           start, chunk);
                    copy->pushed += copy->step;
                    copy->reading.at = copy->start + (double)copy->pushed * 1000.0 / (double)copy->rate;
                    report_chunk(ratingReport, copy->report, chunk, end, at);
                    report_hist(ratingReport, copy->report, copy->analyzer->private_lag_histogram,
                                RATING_WINDOW_MS + 1, chunk->metrics.lag_histogram_ms, audio_end);
                    rating_mark(&copy->marks, &copy->markCount, &copy->markAlloc, chunk,
                                copy->start);
                }
            }
        }
        if (ratingCopyCount) ss_song_push(ratingModule, song, step, rate);
        ss_tick(ratingModule);
        SsReading songReading;
        int haveSong = ss_song_read(ratingModule, &songReading);
        if (haveSong) songReading.segment = round(songReading.segment);
        report_song(ratingReport, haveSong ? &songReading : NULL,
                    ratingCopyCount ? ratingCopies[0].reading.at : 0.0);

        if (ratingOwn >= 0) {
            SsReading reading;
            int found = ss_read(ratingModule, ratingOwn, &reading);
            int member = report_own(ratingReport);

            if (found) reading.segment = round(reading.segment);
            report_take(ratingReport, member, block, step, rate);
            if (found) report_member_tick(ratingReport, member, &reading);
            if (ratingSolo && chunk) {
                int hop = rate / 1000;
                int block_start, start;
                double frame_ms, end, audio_end, audio_start, at;
                RatingReading own;

                if (hop < 1) hop = 1;
                block_start = (int)(ratingSoloAt / hop);
                start = block_start - RATING_ANALYZER_DELAY;
                frame_ms = ratingSolo->frame_duration_ms;
                end = (double)(start + 100) * frame_ms;
                audio_end = report_taken(ratingReport, member);
                audio_start = audio_end - (double)step * 1000.0 / (double)rate;
                at = audio_start + (double)(start + 100 - block_start) * frame_ms;

                analyzer_analyze_chunk(ratingSolo, block, step, rate, 0, start, chunk);
                ratingSoloAt += step;
                own.segment = found ? reading.segment : 0.0;
                /* The grid and the peak marks share the analyzer's clock, which starts
                   over with each sound. The take keeps earlier sounds, so the report
                   offset carries the lines onto the take's exact written audio time. */
                own.at = (double)ratingSoloAt * 1000.0 / (double)rate;
                report_chunk(ratingReport, member, chunk, end, at);
                /* The history panel's gold line is the segment the accumulated history reads. */
                report_hist(ratingReport, member, ratingSolo->private_lag_histogram,
                            RATING_WINDOW_MS + 1, chunk->metrics.lag_histogram_ms, audio_end);
                rating_mark(&ratingOwnMarks, &ratingOwnMarkCount, &ratingOwnMarkAlloc, chunk, 0.0);
                if (looped)
                    report_loop(ratingReport, member,
                                ratingLoopMark ? own.at - ratingLoopAgo : own.at, own.at);
                pattern_tick(&ratingOwnPattern, &own, ratingOwnMarks, ratingOwnMarkCount,
                             ratingReport, member);
                report_pending(ratingReport, member, ratingOwnPattern.line, own.segment, own.at);
                if (ratingOwnPattern.fresh) {
                    ratingOwnPattern.fresh = 0;
                    report_pattern(ratingReport, member, ratingOwnPattern.done.from,
                                   ratingOwnPattern.done.to, own.at);
                }
                ratingSegment = ratingOwnPattern.grid > 0.0 ? ratingOwnPattern.grid : own.segment;
                ratingValue = ratingOwnPattern.rating;
            }
        }
        /* Every stems member is its own solo group: its own lag curve histogram
           gives its segment and its own analyzer cuts its patterns. */
        for (int i = 0; i < ratingCopyCount; i++) {
            RatingCopy *copy = &ratingCopies[i];
            SsReading reading;
            int found = ss_read(ratingModule, copy->member, &reading);

            if (found) {
                reading.segment = round(reading.segment);
                report_member_tick(ratingReport, copy->report, &reading);
            }
            copy->reading.segment = found ? reading.segment : 0.0;
            if (looped)
                report_loop(ratingReport, copy->report,
                            ratingLoopMark ? copy->reading.at - ratingLoopAgo : copy->reading.at,
                            copy->reading.at);
            pattern_tick(&copy->pattern, &copy->reading, copy->marks, copy->markCount,
                         ratingReport, copy->report);
            report_pending(ratingReport, copy->report, copy->pattern.line,
                           copy->reading.segment, copy->reading.at);
            if (copy->pattern.fresh) {
                copy->pattern.fresh = 0;
                report_pattern(ratingReport, copy->report, copy->pattern.done.from,
                               copy->pattern.done.to, copy->reading.at);
            }
        }
        if (ratingOwn < 0 && ratingCopyCount) {
            ratingSegment = haveSong && songReading.segment > 0.0 ? songReading.segment
                          : ratingCopies[0].pattern.grid > 0.0 ? ratingCopies[0].pattern.grid
                                                             : ratingCopies[0].reading.segment;
            ratingValue = ratingCopies[0].pattern.rating;
        }
        double songSegment = haveSong ? songReading.segment : 0.0;

        LeaveCriticalSection(&ratingModuleLock);
        LeaveCriticalSection(&stemLock);

        if (songSegment > 0.0) loopSegment = songSegment / 1000.0;
        else if (ratingCopyCount && ratingCopies[0].pattern.grid > 0.0)
            loopSegment = ratingCopies[0].pattern.grid / 1000.0;
        rating_patterns();
    }

    free(block);
    free(song);
    free(chunk);
    return 0;
}

static void crucible_say(const CrucibleTake *job, const char *format, ...)
{
    char name[256], detail[256], line[420];
    va_list args;

    WideCharToMultiByte(CP_ACP, 0, job->name, -1, name, sizeof name, NULL, NULL);
    va_start(args, format);
    vsnprintf(detail, sizeof detail, format, args);
    va_end(args);
    snprintf(line, sizeof line, "crucible: %s %s", name, detail);
    EnterCriticalSection(&crucibleSayLock);
    console_line(line);
    log_trace("%s\n", line);
    LeaveCriticalSection(&crucibleSayLock);
}

static void crucible_run(CrucibleTake *job)
{
    crucible_process(job);
    free(job);
}

static uint64_t crucible_key_hash(const wchar_t *key)
{
    uint64_t hash = 1469598103934665603ULL;
    size_t length = key ? wcslen(key) : 0;

    while (length && (key[length - 1] == L'\\' || key[length - 1] == L'/')) length--;
    for (size_t i = 0; i < length; i++) {
        wchar_t c = key[i];

        if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
        if (c == L'/') c = L'\\';
        hash ^= (unsigned short)c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

static void crucible_pipe_name(const wchar_t *key, wchar_t *out, size_t size)
{
    swprintf(out, size, L"\\\\.\\pipe\\RestlessVirtuosoCrucible-%016llx",
             (unsigned long long)crucible_key_hash(key));
}

static void crucible_mutex_name(const wchar_t *key, const wchar_t *kind, wchar_t *out, size_t size)
{
    swprintf(out, size, L"Local\\RestlessVirtuosoCrucible%s-%016llx", kind,
             (unsigned long long)crucible_key_hash(key));
}

static int crucible_write_all(HANDLE pipe, const void *data, size_t bytes)
{
    const char *at = data;

    while (bytes) {
        DWORD chunk = bytes > (1u << 20) ? (1u << 20) : (DWORD)bytes, written = 0;

        if (!WriteFile(pipe, at, chunk, &written, NULL) || !written) return 0;
        at += written;
        bytes -= written;
    }
    return 1;
}

static int crucible_read_all(HANDLE pipe, void *data, size_t bytes)
{
    char *at = data;

    while (bytes) {
        DWORD chunk = bytes > (1u << 20) ? (1u << 20) : (DWORD)bytes, read = 0;

        if (!ReadFile(pipe, at, chunk, &read, NULL) || !read) return 0;
        at += read;
        bytes -= read;
    }
    return 1;
}

static int crucible_send_job(HANDLE pipe, const CrucibleTake *job)
{
    CrucibleWire wire;
    drwav_uint64 sent = 0;

    memset(&wire, 0, sizeof wire);
    wire.magic = CRUCIBLE_MAGIC;
    wire.frames = job->frames;
    wire.offset = job->offset;
    wire.rate = job->rate;
    wire.shared = job->shared;
    wire.looped = job->looped;
    wire.loopLength = job->loopLength;
    wire.loopStart = job->loopStart;
    wire.pattern = job->pattern;
    wcsncpy(wire.base, job->base, sizeof wire.base / sizeof *wire.base - 1);
    wcsncpy(wire.name, job->name, sizeof wire.name / sizeof *wire.name - 1);
    wcsncpy(wire.stems, job->stems, sizeof wire.stems / sizeof *wire.stems - 1);
    strncpy(wire.report, job->report, sizeof wire.report - 1);
    if (!crucible_write_all(pipe, &wire, sizeof wire)) return 0;

    for (TakeChunk *chunk = job->first; chunk; chunk = chunk->next) {
        if (!crucible_write_all(pipe, chunk->samples, chunk->frames * sizeof *chunk->samples)) return 0;
        sent += chunk->frames;
    }
    if (sent != job->frames) return 0;

    unsigned char ack = 0;
    return crucible_read_all(pipe, &ack, 1) && ack == 1;
}

static HANDLE crucible_open_pipe(const wchar_t *key)
{
    wchar_t name[96];

    crucible_pipe_name(key, name, sizeof name / sizeof *name);
    return CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
}

static int crucible_spawn_worker(const wchar_t *key)
{
    wchar_t exe[MAX_PATH], command[4096];
    STARTUPINFOW info;
    PROCESS_INFORMATION process;

    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return 0;
    if (swprintf(command, sizeof command / sizeof *command, L"\"%ls\" --crucible \"%ls\"",
                 exe, key) < 0) return 0;

    memset(&info, 0, sizeof info);
    info.cb = sizeof info;
    if (!CreateProcessW(exe, command, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, NULL,
                        &info, &process)) {
        log_error("Could not start the crucible worker for '%ls' (error %lu).\n",
                  key, GetLastError());
        return 0;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return 1;
}

static HANDLE crucible_connect(const wchar_t *key)
{
    HANDLE pipe = crucible_open_pipe(key);
    if (pipe != INVALID_HANDLE_VALUE) return pipe;

    wchar_t mutexName[96];
    crucible_mutex_name(key, L"Start", mutexName, sizeof mutexName / sizeof *mutexName);
    HANDLE start = CreateMutexW(NULL, FALSE, mutexName);
    if (start) WaitForSingleObject(start, INFINITE);

    for (int cycle = 0; cycle < 3; cycle++) {
        pipe = crucible_open_pipe(key);
        if (pipe != INVALID_HANDLE_VALUE) break;
        if (!crucible_spawn_worker(key)) break;
        for (int attempt = 0; attempt < 500; attempt++) {
            Sleep(10);
            pipe = crucible_open_pipe(key);
            if (pipe != INVALID_HANDLE_VALUE) break;
        }
        if (pipe != INVALID_HANDLE_VALUE) break;
    }

    if (start) {
        ReleaseMutex(start);
        CloseHandle(start);
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        log_error("Could not connect to the crucible worker for '%ls'.\n", key);
        return NULL;
    }
    return pipe;
}

static HANDLE cruciblePipe;
static wchar_t cruciblePipeKey[1200];

static DWORD WINAPI crucible_sender(void *unused)
{
    (void)unused;

    for (;;) {
        WaitForSingleObject(crucibleWake, INFINITE);
        for (;;) {
            EnterCriticalSection(&crucibleLock);
            CrucibleTake *job = crucibleHead;
            if (job) {
                crucibleHead = job->next;
                if (!crucibleHead) crucibleTail = NULL;
                crucibleCount--;
            }
            LeaveCriticalSection(&crucibleLock);
            if (!job) break;

            int sent = 0;
            for (int attempt = 0; attempt < 2 && !sent; attempt++) {
                if (!cruciblePipe || wcscmp(cruciblePipeKey, job->key)) {
                    if (cruciblePipe) CloseHandle(cruciblePipe);
                    cruciblePipe = crucible_connect(job->key);
                    cruciblePipeKey[0] = 0;
                    if (!cruciblePipe) break;
                    wcsncpy(cruciblePipeKey, job->key, sizeof cruciblePipeKey / sizeof *cruciblePipeKey - 1);
                    cruciblePipeKey[sizeof cruciblePipeKey / sizeof *cruciblePipeKey - 1] = 0;
                }
                if (crucible_send_job(cruciblePipe, job)) sent = 1;
                else {
                    CloseHandle(cruciblePipe);
                    cruciblePipe = NULL;
                    cruciblePipeKey[0] = 0;
                }
            }
            if (!sent) log_error("crucible: could not send '%ls' to its worker.\n", job->name);
            free_take(job->first);
            free(job);
        }
        if (crucibleQuit) break;
    }

    if (cruciblePipe) {
        CloseHandle(cruciblePipe);
        cruciblePipe = NULL;
    }
    return 0;
}

static void crucible_push(CrucibleTake *job)
{
    if (!crucibleThread) {
        log_error("crucible: worker sender is not running; dropping '%ls'.\n", job->name);
        free_take(job->first);
        free(job);
        return;
    }

    job->next = NULL;
    EnterCriticalSection(&crucibleLock);
    if (crucibleTail) crucibleTail->next = job;
    else crucibleHead = job;
    crucibleTail = job;
    crucibleCount++;
    LeaveCriticalSection(&crucibleLock);
    SetEvent(crucibleWake);
}

static void crucible_start(void)
{
    InterlockedExchange(&crucibleQuit, 0);
    crucibleWake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!crucibleWake) return;
    crucibleThread = CreateThread(NULL, 0, crucible_sender, NULL, 0, NULL);
    if (!crucibleThread) {
        CloseHandle(crucibleWake);
        crucibleWake = NULL;
    }
}

static void crucible_stop(void)
{
    if (crucibleThread) {
        ULONGLONG at = GetTickCount64();

        InterlockedExchange(&crucibleQuit, 1);
        SetEvent(crucibleWake);
        WaitForSingleObject(crucibleThread, INFINITE);
        log_trace("shutdown: crucible sender stopped after %llu ms\n",
                  (unsigned long long)(GetTickCount64() - at));
        CloseHandle(crucibleThread);
        crucibleThread = NULL;
    }
    if (crucibleWake) {
        CloseHandle(crucibleWake);
        crucibleWake = NULL;
    }
    EnterCriticalSection(&crucibleLock);
    while (crucibleHead) {
        CrucibleTake *job = crucibleHead;
        crucibleHead = job->next;
        free_take(job->first);
        free(job);
    }
    crucibleTail = NULL;
    crucibleCount = 0;
    LeaveCriticalSection(&crucibleLock);
}

static void rating_start(void)
{
    if (ratingThread || (int)g.rate < 1000) return;

    /* The instance's own side, plus one member for every stem the folder can hold. */
    ratingModule = ss_create(QUEUE_FILES + 1);
    if (!ratingModule) {
        log_error("Out of memory for the analyzer.\n");
        return;
    }
    ratingFeedSize = (int)g.rate * 8;
    ratingFeed = malloc((size_t)ratingFeedSize * sizeof *ratingFeed);
    ratingWake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!ratingFeed || !ratingWake) {
        log_error("Out of memory for the analyzer's audio buffer.\n");
        free(ratingFeed);
        ratingFeed = NULL;
        if (ratingWake) {
            CloseHandle(ratingWake);
            ratingWake = NULL;
        }
        ss_destroy(ratingModule);
        ratingModule = NULL;
        return;
    }

    crucible_start();
    ratingStarted = 1;
    ratingSound = g.soundNumber;
    ratingThread = CreateThread(NULL, 8u << 20, rating_worker, NULL, 0, NULL);
}

static void rating_stop(void)
{
    if (ratingThread) {
        ULONGLONG at = GetTickCount64();

        InterlockedExchange(&ratingQuit, 1);
        SetEvent(ratingWake);
        /* The worker only ever waits out its own poll, so the report waits for it to
           stop writing rather than closing a handle it may still be writing through. */
        WaitForSingleObject(ratingThread, INFINITE);
        log_trace("shutdown: rating thread stopped after %llu ms\n",
                  (unsigned long long)(GetTickCount64() - at));
        CloseHandle(ratingThread);
        ratingThread = NULL;
    }
    if (ratingWake) {
        CloseHandle(ratingWake);
        ratingWake = NULL;
    }
    crucible_stop();
    if (ratingReport) {
        ULONGLONG at = GetTickCount64();

        report_finish(ratingReport);
        log_trace("shutdown: report finished in %llu ms\n", (unsigned long long)(GetTickCount64() - at));
        ratingReport = NULL;
    }
    if (ratingStarted) {
        rating_drop();
        ratingStarted = 0;
    }
    free(ratingFeed);
    ratingFeed = NULL;
    ratingFeedCount = ratingHead = ratingTail = 0;
    if (spawnedStems) {
        CloseHandle(spawnedStems);
        spawnedStems = NULL;
    }
}

static void rating_request(int mode, const wchar_t *folder)
{
    EnterCriticalSection(&ratingLock);
    ratingRequestMode = mode;
    wcsncpy(ratingRequestFolder, folder, 1023);
    ratingRequestFolder[1023] = 0;
    InterlockedIncrement(&ratingRequest);
    LeaveCriticalSection(&ratingLock);
}

static void recording_audio(const float *samples, int frames)
{
    if (!recording.active) return;

    EnterCriticalSection(&recordingLock);
    if (!recording.last || recording.last->frames + (size_t)frames > TAKE_CHUNK) {
        TakeChunk *chunk = malloc(sizeof *chunk);
        float *block = malloc((size_t)TAKE_CHUNK * sizeof *block);
        if (!chunk || !block) {
            free(chunk);
            free(block);
            recording.active = 0;
        } else {
            chunk->next = NULL;
            chunk->frames = 0;
            chunk->samples = block;
            if (recording.last) recording.last->next = chunk;
            else recording.first = chunk;
            recording.last = chunk;
        }
    }
    if (recording.active) {
        memcpy(recording.last->samples + recording.last->frames, samples, (size_t)frames * sizeof *samples);
        recording.last->frames += (size_t)frames;
        recording.frames += (drwav_uint64)frames;
    }
    LeaveCriticalSection(&recordingLock);
}

static void make_folders(const wchar_t *path)
{
    wchar_t buffer[1024];
    wcsncpy(buffer, path, 1023);
    buffer[1023] = 0;

    for (wchar_t *p = buffer + 3; *p; p++) {
        if (*p != L'\\') continue;
        *p = 0;
        CreateDirectoryW(buffer, NULL);
        *p = L'\\';
    }
    CreateDirectoryW(buffer, NULL);
}

static int spawn_stems(const wchar_t *folder, int archive)
{
    wchar_t exe[MAX_PATH], command[2048 + MAX_PATH];
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return 0;
    swprintf(command, sizeof command / sizeof *command, archive ? L"\"%ls\" \"%ls\"" : L"\"%ls\" \"%ls\" --no-archive",
             exe, folder);

    STARTUPINFOW info;
    PROCESS_INFORMATION process;
    memset(&info, 0, sizeof info);
    info.cb = sizeof info;
    if (!CreateProcessW(exe, command, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, NULL, &info, &process)) {
        log_error("Could not start a stems instance for '%ls' (error %lu).\n", folder, GetLastError());
        return 0;
    }

    if (spawnedStems) CloseHandle(spawnedStems);
    spawnedStems = process.hProcess;
    CloseHandle(process.hThread);
    return 1;
}

/* A bare double-click opens the stems of one of the projects at random. The projects
   are drawn as the scan goes, so no list is kept. */
static int spawn_random_stems(void)
{
    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(RATING_PROJECTS L"\\*", &entry);
    if (find == INVALID_HANDLE_VALUE) return 0;

    wchar_t stems[1200], pick[1200];
    int count = 0;
    do {
        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..")) continue;
        swprintf(stems, 1200, L"%ls\\%ls\\[stems]", RATING_PROJECTS, entry.cFileName);
        if (!is_folder_w(stems)) continue;
        if (rand() % ++count == 0) wcscpy(pick, stems);
    } while (FindNextFileW(find, &entry));
    FindClose(find);

    return count && spawn_stems(pick, 1);
}

/* The stems instance playing a folder and its [stems] path. */
static int stems_instance(wchar_t *folder, size_t size)
{
    open_cue();
    if (!cue) return 0;

    DWORD pid = cue->pid;
    if (!pid || pid == GetCurrentProcessId()) return 0;

    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) return 0;

    int alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    if (!alive || !cue->stems[0] || !cue->rate) return 0;

    if (folder) {
        wcsncpy(folder, cue->stems, size - 1);
        folder[size - 1] = 0;
    }
    return 1;
}

/* The take as its stem holds it: silence for the place it sits in the song. */
static float *take_audio(TakeChunk *first, drwav_uint64 frames, drwav_uint64 pad,
                         drwav_uint64 skip, drwav_uint64 *length)
{
    drwav_uint64 total = frames > skip ? frames - skip : 0;
    *length = pad + total;

    float *audio = calloc(*length ? (size_t)*length : 1, sizeof *audio);
    if (!audio) return NULL;

    drwav_uint64 at = 0, dropped = 0;
    for (TakeChunk *chunk = first; chunk && at < total; chunk = chunk->next) {
        size_t start = 0;
        if (dropped < skip) {
            size_t drop = chunk->frames < skip - dropped ? chunk->frames : (size_t)(skip - dropped);
            start = drop;
            dropped += drop;
            if (start == chunk->frames) continue;
        }

        size_t count = chunk->frames - start;
        if (at + count > total) count = (size_t)(total - at);
        memcpy(audio + pad + at, chunk->samples + start, count * sizeof *audio);
        at += count;
    }

    return audio;
}

static int write_wav(const wchar_t *path, const float *samples, drwav_uint64 frames, unsigned rate)
{
    drwav_data_format format;
    memset(&format, 0, sizeof format);
    format.container = drwav_container_riff;
    format.format = DR_WAVE_FORMAT_PCM;
    format.channels = 1;
    format.sampleRate = rate;
    format.bitsPerSample = 16;

    drwav file;
    drwav_int16 *block = malloc((size_t)TAKE_CHUNK * sizeof *block);
    if (!block || !drwav_init_file_write_w(&file, path, &format, NULL)) {
        log_error("Could not write '%ls'.\n", path);
        free(block);
        return 0;
    }

    for (drwav_uint64 written = 0; written < frames;) {
        drwav_uint64 count = frames - written < TAKE_CHUNK ? frames - written : TAKE_CHUNK;
        drwav_f32_to_s16(block, samples + written, (size_t)count);
        drwav_write_pcm_frames(&file, count, block);
        written += count;
    }
    drwav_uninit(&file);
    free(block);
    return 1;
}

/* The take is named after the sound that played it, or after the audio device that
   played one with no sound, so two devices' takes in one song can be told apart. */
static void recording_name(wchar_t *out, size_t size)
{
    out[0] = 0;
    if (!recording.number || !recording.sound[0]) {
        wchar_t device[128] = L"";
        MultiByteToWideChar(CP_ACP, 0, g.driverName, -1, device, 128);
        for (wchar_t *p = device; *p; p++)
            if (wcschr(L"\\/:*?\"<>|", *p)) *p = L'-';
        if (device[0]) swprintf(out, size, L"%d %ls", g.inCh[0] + 1, device);
        else wcsncpy(out, L"audio", size - 1);
        out[size - 1] = 0;
        return;
    }

    wchar_t sound[128] = L"";
    MultiByteToWideChar(CP_ACP, 0, recording.sound, -1, sound, 128);
    for (wchar_t *p = sound; *p; p++)
        if (wcschr(L"\\/:*?\"<>|", *p)) *p = L'-';

    if (sound[0]) swprintf(out, size, L"%d %ls", recording.number, sound);
    else swprintf(out, size, L"%d", recording.number);
}

/* The name an instrument report goes by: its MIDI device and channel, or its audio
   device and input. */
static void report_name_utf8(char *out, size_t size)
{
    wchar_t name[200] = L"", device[128] = L"";
    int channel;

    out[0] = 0;
    if (g.midiInIndex >= 0) {
        MIDIINCAPS caps;

        if (midiInGetDevCaps((UINT)g.midiInIndex, &caps, sizeof caps) == MMSYSERR_NOERROR)
            MultiByteToWideChar(CP_ACP, 0, caps.szPname, -1, device, 127);
        channel = g.midiChannel;
    } else {
        MultiByteToWideChar(CP_ACP, 0, g.driverName, -1, device, 127);
        channel = g.inCh[0] + 1;
    }
    for (wchar_t *p = device; *p; p++)
        if (wcschr(L"\\/:*?\"<>|", *p)) *p = L'-';
    if (device[0] && channel > 0) swprintf(name, 200, L"%d %ls", channel, device);
    else if (device[0]) wcsncpy(name, device, 199);
    else wcscpy(name, L"audio");
    name[199] = 0;
    WideCharToMultiByte(CP_UTF8, 0, name, -1, out, (int)size, NULL, NULL);
}

/* A stem is one voice of the sound its name starts with, and voices collide by mode:
   every drum sample set with every other, a VST preset only with the same sound
   number, and an `audio` take with another take of the same device input. Two that
   collide are one member, so a new take joins the one stem it shares. */

enum { MODE_AUDIO, MODE_SAMPLES, MODE_SYNTH };

/* A stem starts with its number and a name: a sound's number and description, or an
   audio take's input channel and device. */
static int stem_parts(const wchar_t *path, const wchar_t **name)
{
    const wchar_t *at = wcsrchr(path, L'\\');
    at = at ? at + 1 : path;

    int number = 0;
    while (*at >= L'0' && *at <= L'9') number = number * 10 + (*at++ - L'0');
    if (*at == L' ') at++;
    *name = at;
    return number;
}

static int kind_mode(const wchar_t *name)
{
    if (wcsstr(name, L" drum samples")) return MODE_SAMPLES;
    if (!wcsncmp(name, L"VST ", 4)) return MODE_SYNTH;
    return MODE_AUDIO;
}

/* The device an audio take is named after, without its channel or extension. */
static void stem_device(const wchar_t *path, wchar_t *device, size_t size)
{
    const wchar_t *name;
    stem_parts(path, &name);

    const wchar_t *dot = wcsrchr(name, L'.');
    size_t length = dot ? (size_t)(dot - name) : wcslen(name);
    if (length >= size) length = size - 1;
    wmemcpy(device, name, length);
    device[length] = 0;
}

/* A device's name without the number that keeps a repeated take's file name unique.
   A device name can end in a number of its own, so a stripped name must still match a
   whole one. */
static void device_base(const wchar_t *device, wchar_t *out, size_t size)
{
    wcsncpy(out, device, size - 1);
    out[size - 1] = 0;

    wchar_t *space = wcsrchr(out, L' ');
    if (!space || !space[1]) return;
    for (const wchar_t *at = space + 1; *at; at++)
        if (*at < L'0' || *at > L'9') return;
    *space = 0;
}

/* Two names of one device differ only by the number that keeps a repeated take's file
   name unique, e.g. `MOTU 828`, `MOTU 828 2` and `MOTU 828 3`. */
static int same_audio_device(const wchar_t *a, const wchar_t *b)
{
    wchar_t baseA[STEM_NAME], baseB[STEM_NAME];

    if (!_wcsicmp(a, b)) return 1;
    device_base(a, baseA, STEM_NAME);
    device_base(b, baseB, STEM_NAME);
    return !_wcsicmp(baseA, b) || !_wcsicmp(a, baseB) || !_wcsicmp(baseA, baseB);
}

static int stems_collide(const wchar_t *a, const wchar_t *b)
{
    const wchar_t *nameA, *nameB;
    int numberA = stem_parts(a, &nameA), numberB = stem_parts(b, &nameB);
    int mode = kind_mode(nameA);
    if (mode != kind_mode(nameB)) return 0;
    if (mode == MODE_SAMPLES) return 1;
    if (numberA != numberB) return 0;
    if (mode == MODE_SYNTH) return 1;

    wchar_t deviceA[STEM_NAME], deviceB[STEM_NAME];
    stem_device(a, deviceA, STEM_NAME);
    stem_device(b, deviceB, STEM_NAME);
    return same_audio_device(deviceA, deviceB);
}

/* The class/sound a stem belongs to is its file's own name, so the collision rules
   read a member's class/sound exactly as they read its stems. */
static void stem_sound(const wchar_t *path, wchar_t *out, size_t size)
{
    const wchar_t *base = wcsrchr(path, L'\\');

    base = base ? base + 1 : path;
    wcsncpy(out, base, size - 1);
    out[size - 1] = 0;
}

static int active_span(const Track *track, double *begin, double *end)
{
    if (!track->rate || !track->samples) return 0;

    drwav_uint64 on = track->frames, off = 0;
    for (drwav_uint64 i = 0; i < track->frames; i++) {
        float peak = 0.0f;
        for (unsigned c = 0; c < track->channels; c++) {
            float value = fabsf(track->samples[i * track->channels + c]);
            if (value > peak) peak = value;
        }
        if (peak <= TASTE_GATE) continue;
        if (on == track->frames) on = i;
        off = i + 1;
    }
    if (on == track->frames) return 0;

    *begin = (double)on / (double)track->rate;
    *end = (double)off / (double)track->rate;
    return 1;
}

static int file_span(const wchar_t *path, double *begin, double *end)
{
    Track track;
    memset(&track, 0, sizeof track);
    if (decode_track(&track, path) != 0) return 0;

    int found = active_span(&track, begin, end);
    free(track.samples);
    return found;
}

static int take_span(TakeChunk *first, drwav_uint64 frames, unsigned rate, drwav_uint64 offset,
                     double *begin, double *end)
{
    if (!rate) return 0;

    drwav_uint64 on = frames, off = 0, at = 0;
    for (TakeChunk *chunk = first; chunk && at < frames; chunk = chunk->next) {
        size_t count = chunk->frames;
        if (at + count > frames) count = (size_t)(frames - at);
        for (size_t i = 0; i < count; i++) {
            if (fabsf(chunk->samples[i]) <= TASTE_GATE) continue;
            if (on == frames) on = at + i;
            off = at + i + 1;
        }
        at += count;
    }
    if (on == frames) return 0;

    *begin = (double)(offset + on) / (double)rate;
    *end = (double)(offset + off) / (double)rate;
    return 1;
}

typedef struct {
    uint32_t rate, blockAlign;
    unsigned long long data, size, length;
} WavInfo;

/* A PCM WAV's frame size and data chunk, so silence can be added without decoding. */
static int wav_info(FILE *file, WavInfo *info)
{
    unsigned char header[12], chunk[8], format[16];
    memset(info, 0, sizeof *info);

    if (fread(header, 1, sizeof header, file) != sizeof header ||
        memcmp(header, "RIFF", 4) || memcmp(header + 8, "WAVE", 4))
        return 0;

    _fseeki64(file, 0, SEEK_END);
    info->length = (unsigned long long)_ftelli64(file);
    _fseeki64(file, 12, SEEK_SET);

    for (;;) {
        if (fread(chunk, 1, sizeof chunk, file) != sizeof chunk) return 0;
        unsigned long long size = (uint32_t)chunk[4] | (uint32_t)chunk[5] << 8 |
                                  (uint32_t)chunk[6] << 16 | (uint32_t)chunk[7] << 24;
        long long at = _ftelli64(file);

        if (!memcmp(chunk, "fmt ", 4)) {
            if (size < 16 || fread(format, 1, 16, file) != 16) return 0;
            info->rate = (uint32_t)format[4] | (uint32_t)format[5] << 8 |
                         (uint32_t)format[6] << 16 | (uint32_t)format[7] << 24;
            info->blockAlign = (uint32_t)(format[12] | format[13] << 8);
            if (!info->blockAlign)
                info->blockAlign = (uint32_t)(format[2] | format[3] << 8) *
                                   (uint32_t)((format[14] | format[15] << 8) / 8);
        } else if (!memcmp(chunk, "data", 4)) {
            info->data = (unsigned long long)at;
            info->size = size;
            break;
        }

        if (_fseeki64(file, at + (long long)size + (long long)(size & 1), SEEK_SET)) return 0;
    }

    return info->rate && info->blockAlign && info->data + info->size <= info->length;
}

static void write_u32(unsigned char *out, uint32_t value)
{
    for (int i = 0; i < 4; i++) out[i] = (unsigned char)(value >> (8 * i));
}

static int copy_bytes(FILE *in, FILE *out, unsigned long long count)
{
    unsigned char buffer[65536];

    while (count) {
        size_t want = count > sizeof buffer ? sizeof buffer : (size_t)count;
        if (fread(buffer, 1, want, in) != want || fwrite(buffer, 1, want, out) != want) return 0;
        count -= want;
    }
    return 1;
}

/* Silence is a stem's position now, so aligning stems rewrites the data chunk of
   each WAV by whole frames. */
static int pad_wav(const wchar_t *path, long long frames)
{
    if (!frames) return 1;

    FILE *file = _wfopen(path, L"rb");
    if (!file) return 0;

    WavInfo info;
    int ok = wav_info(file, &info);
    long long bytes = frames * (long long)info.blockAlign;
    long long dataSize = (long long)info.size + bytes;
    long long total = (long long)info.length + bytes;
    if (!ok || dataSize < 0 || dataSize > 0xffffffffLL || total > 0xffffffffLL) {
        fclose(file);
        return 0;
    }

    size_t length = wcslen(path);
    wchar_t *temp = malloc((length + 5) * sizeof *temp);
    if (!temp) {
        fclose(file);
        return 0;
    }
    swprintf(temp, length + 5, L"%ls.tmp", path);

    FILE *out = _wfopen(temp, L"wb");
    if (!out) {
        free(temp);
        fclose(file);
        return 0;
    }

    if (_fseeki64(file, 0, SEEK_SET)) ok = 0;
    if (ok) ok = copy_bytes(file, out, info.data);
    unsigned char zeros[4096] = {0};
    for (long long left = bytes; ok && left > 0; ) {
        size_t count = left > (long long)sizeof zeros ? sizeof zeros : (size_t)left;
        if (fwrite(zeros, 1, count, out) != count) ok = 0;
        left -= (long long)count;
    }
    if (ok && bytes < 0 && _fseeki64(file, -bytes, SEEK_CUR)) ok = 0;
    if (ok) ok = copy_bytes(file, out, bytes < 0 ? (unsigned long long)dataSize : info.size);
    if (ok) ok = copy_bytes(file, out, info.length - info.data - info.size);

    unsigned char riff[4], data[4];
    write_u32(riff, (uint32_t)(total - 8));
    write_u32(data, (uint32_t)dataSize);
    if (ok && (_fseeki64(out, 4, SEEK_SET) || fwrite(riff, 1, 4, out) != 4 ||
               _fseeki64(out, (long long)info.data - 4, SEEK_SET) || fwrite(data, 1, 4, out) != 4))
        ok = 0;

    if (fclose(out)) ok = 0;
    fclose(file);

    if (ok) ok = MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    else DeleteFileW(temp);

    free(temp);
    return ok;
}

static int is_wav_name(const wchar_t *name)
{
    const wchar_t *dot = wcsrchr(name, L'.');
    return dot && !_wcsicmp(dot, L".wav");
}

static unsigned wav_rate(const wchar_t *path)
{
    FILE *file = _wfopen(path, L"rb");
    if (!file) return 0;

    WavInfo info;
    int ok = wav_info(file, &info);
    fclose(file);
    return ok ? info.rate : 0;
}

static wchar_t **stem_wavs(const wchar_t *folder, int *countOut)
{
    size_t length = wcslen(folder);
    wchar_t *pattern = malloc((length + 3) * sizeof *pattern);
    *countOut = 0;
    if (!pattern) return NULL;
    swprintf(pattern, length + 3, L"%ls\\*", folder);

    wchar_t **files = NULL;
    int count = 0, alloc = 0;
    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find == INVALID_HANDLE_VALUE) return NULL;

    do {
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_wav_name(entry.cFileName)) continue;
        if (count == alloc) {
            int grown = alloc ? alloc * 2 : 8;
            wchar_t **more = realloc(files, (size_t)grown * sizeof *more);
            if (!more) break;
            files = more;
            alloc = grown;
        }
        size_t fileLength = length + wcslen(entry.cFileName) + 2;
        wchar_t *file = malloc(fileLength * sizeof *file);
        if (!file) continue;
        swprintf(file, fileLength, L"%ls\\%ls", folder, entry.cFileName);
        files[count++] = file;
    } while (FindNextFileW(find, &entry));
    FindClose(find);
    *countOut = count;
    return files;
}

/* Trims the leading silence from every WAV stem and returns the seconds removed. */
static double shift_stems(const wchar_t *folder)
{
    int count = 0;
    wchar_t **files = stem_wavs(folder, &count);

    double origin = 0.0;
    int found = 0;
    for (int i = 0; i < count; i++) {
        double first, last;
        if (file_span(files[i], &first, &last) && (!found || first < origin)) {
            origin = first;
            found = 1;
        }
    }

    if (found && origin > 0.0) {
        for (int i = 0; i < count; i++) {
            unsigned rate = wav_rate(files[i]);
            if (rate) pad_wav(files[i], -(long long)llround(origin * (double)rate));
        }
        log_trace("trimmed %.3fs of leading silence from the stems\n", origin);
    } else origin = 0.0;

    for (int i = 0; i < count; i++) free(files[i]);
    free(files);
    return origin;
}

/* Pads every WAV stem with leading silence so an earlier take aligns with them. */
static void pad_stems(const wchar_t *folder, double seconds)
{
    int count = 0;
    wchar_t **files = stem_wavs(folder, &count);

    for (int i = 0; i < count; i++) {
        unsigned rate = wav_rate(files[i]);
        if (rate) pad_wav(files[i], (long long)llround(seconds * (double)rate));
        free(files[i]);
    }
    free(files);
}

/* The playlist can still have a stem open while it decodes it, which Windows reports
   as a sharing violation or as access denied. */
static int stem_busy(void)
{
    DWORD error = GetLastError();

    return error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED;
}

static int delete_stem(const wchar_t *path)
{
    for (int tries = 0; tries < 20; tries++) {
        if (DeleteFileW(path)) return 1;
        if (!stem_busy()) return 0;
        Sleep(10);
    }
    return 0;
}

static int replace_stem(const wchar_t *from, const wchar_t *to)
{
    for (int tries = 0; tries < 20; tries++) {
        if (MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 1;
        if (!stem_busy()) return 0;
        Sleep(10);
    }
    return 0;
}

/* Crossfades the take into the stem's audio at the pattern's first sample and backwards
   from its last, so the audio already in the stem fades through the take's edges. A
   NULL take crossfades the stem's audio to silence over the same span, clearing it. */
static void crossfade_take(float *mix, drwav_uint64 frames, const float *take, drwav_uint64 takeFrames,
                           drwav_uint64 from, drwav_uint64 to, unsigned rate)
{
    if (!take) takeFrames = frames;
    if (to > frames) to = frames;
    if (to > takeFrames) to = takeFrames;
    if (from > to) from = to;
    for (drwav_uint64 i = 0; i < frames; i++)
        if (i < from || i >= to) mix[i] += take && i < takeFrames ? take[i] : 0.0f;

    if (!rate || from >= to) return;

    drwav_uint64 span = to - from, half = span / 2;
    double low = 999000.0 / (double)rate;
    double maxHigh = half > 1 ? (double)(half - 1) * 1000.0 / (double)rate : low;
    double high = maxHigh < 4999.0 ? maxHigh : 4999.0;
    if (high < low) high = low;

    t_crossfade_state cf;
    int warm = (int)ceil(high * (double)rate / 1000.0) + 1;
    drwav_uint64 mid = from + span / 2;

    crossfade_init(&cf, (double)rate, low, high);
    for (int w = 0; w < warm; w++) {
        double m1, m2, sum;
        int busy;
        crossfade_process(&cf, 0.0, 0.0, 0.0, &m1, &m2, &sum, &busy);
    }
    for (drwav_uint64 i = from; i < mid; i++) {
        double m1, m2, sum;
        int busy;
        crossfade_process(&cf, 1.0, (double)mix[i], take ? (double)take[i] : 0.0, &m1, &m2, &sum, &busy);
        mix[i] = (float)sum;
    }

    crossfade_init(&cf, (double)rate, low, high);
    for (int w = 0; w < warm; w++) {
        double m1, m2, sum;
        int busy;
        crossfade_process(&cf, 0.0, 0.0, 0.0, &m1, &m2, &sum, &busy);
    }
    for (drwav_uint64 j = to; j-- > mid;) {
        double m1, m2, sum;
        int busy;
        crossfade_process(&cf, 1.0, (double)mix[j], take ? (double)take[j] : 0.0, &m1, &m2, &sum, &busy);
        mix[j] = (float)sum;
    }
}

static int mix_track(float **mix, drwav_uint64 *total, const Track *track)
{
    if (track->frames > *total) {
        float *grown = realloc(*mix, (size_t)track->frames * sizeof *grown);
        if (!grown) return 0;
        memset(grown + *total, 0, (size_t)(track->frames - *total) * sizeof *grown);
        *mix = grown;
        *total = track->frames;
    }
    if (!*mix) return 0;
    for (drwav_uint64 at = 0; at < track->frames; at++) {
        float value = 0.0f;
        for (unsigned c = 0; c < track->channels; c++)
            value += track->samples[at * track->channels + c];
        (*mix)[at] += value / (float)track->channels;
    }
    return 1;
}

static int better_stem(const wchar_t *a, const wchar_t *b)
{
    const wchar_t *baseA = wcsrchr(a, L'\\'), *baseB = wcsrchr(b, L'\\');
    baseA = baseA ? baseA + 1 : a;
    baseB = baseB ? baseB + 1 : b;
    int wavA = is_wav_name(baseA), wavB = is_wav_name(baseB);
    if (wavA != wavB) return wavA > wavB;
    size_t lenA = wcslen(baseA), lenB = wcslen(baseB);
    return lenA < lenB || (lenA == lenB && _wcsicmp(baseA, baseB) < 0);
}

/* Merges any colliding stems already on disk into one WAV stem, keeping stems at
   different sample rates apart. Returns the number of audio stems found. */
static int merge_collisions(const wchar_t *folder)
{
    size_t length = wcslen(folder);
    wchar_t *pattern = malloc((length + 3) * sizeof *pattern);
    if (!pattern) return 0;
    swprintf(pattern, length + 3, L"%ls\\*", folder);

    wchar_t **files = NULL;
    int count = 0, alloc = 0;
    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_audio_name(entry.cFileName))
                continue;

            if (count == alloc) {
                int grown = alloc ? alloc * 2 : 8;
                wchar_t **more = realloc(files, (size_t)grown * sizeof *more);
                if (!more) break;
                files = more;
                alloc = grown;
            }
            size_t fileLength = length + wcslen(entry.cFileName) + 2;
            wchar_t *file = malloc(fileLength * sizeof *file);
            if (!file) continue;
            swprintf(file, fileLength, L"%ls\\%ls", folder, entry.cFileName);
            files[count++] = file;
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }

    int present = count;
    char *done = count ? calloc((size_t)count, 1) : NULL;
    int *group = count ? malloc((size_t)count * sizeof *group) : NULL;
    if (done && group) {
        for (int i = 0; i < count; i++) {
            if (done[i]) continue;
            done[i] = 1;
            int members = 0, targetPos = 0;
            group[members++] = i;
            for (int j = i + 1; j < count; j++) {
                if (done[j] || !stems_collide(files[i], files[j])) continue;
                done[j] = 1;
                group[members++] = j;
            }
            if (members < 2) continue;

            for (int m = 1; m < members; m++)
                if (better_stem(files[group[m]], files[group[targetPos]])) targetPos = m;
            int target = group[targetPos];
            if (!is_wav_name(files[target])) continue;

            Track first;
            if (decode_track(&first, files[target]) != 0) continue;
            float *mix = NULL;
            drwav_uint64 total = 0;
            if (!mix_track(&mix, &total, &first)) {
                free(first.samples);
                continue;
            }
            unsigned rate = first.rate;
            free(first.samples);

            char *joined = calloc((size_t)members, 1);
            int joinedCount = 0;
            if (joined) {
                joined[targetPos] = 1;
                joinedCount = 1;
            }
            for (int m = 0; m < members && joined; m++) {
                if (m == targetPos) continue;
                Track old;
                if (decode_track(&old, files[group[m]]) != 0) continue;
                if (old.rate != rate) {
                    log_trace("%ls is at %u Hz, kept apart from %ls\n",
                              files[group[m]], old.rate, files[target]);
                    free(old.samples);
                    continue;
                }
                if (!mix_track(&mix, &total, &old)) {
                    free(old.samples);
                    continue;
                }
                free(old.samples);
                joined[m] = 1;
                joinedCount++;
            }

            if (joinedCount > 1) {
                wchar_t temp[1420];
                swprintf(temp, 1420, L"%ls.tmp", files[target]);
                int ok = write_wav(temp, mix, total, rate);
                if (ok && !replace_stem(temp, files[target])) {
                    log_error("Could not replace '%ls' (error %lu).\n", files[target], GetLastError());
                    DeleteFileW(temp);
                    ok = 0;
                }
                if (ok) {
                    for (int m = 0; m < members; m++)
                        if (m != targetPos && joined[m] && !delete_stem(files[group[m]]))
                            log_error("Could not delete '%ls' (error %lu).\n",
                                      files[group[m]], GetLastError());
                    log_trace("merged %d colliding stems into %ls\n", joinedCount, files[target]);
                }
            }
            free(joined);
            free(mix);
        }
    }
    free(done);
    free(group);
    for (int i = 0; i < count; i++) free(files[i]);
    free(files);
    return present;
}

/* A member is one voice, so its take joins the member's one stem instead of starting
   another file. Colliding stems already on disk are merged by merge_collisions. */
static int merge_stem(const wchar_t *folder, const wchar_t *base, const float *take,
                      drwav_uint64 frames, unsigned rate,
                      drwav_uint64 cutBegin, drwav_uint64 cutEnd,
                      drwav_uint64 clearBegin, drwav_uint64 clearEnd)
{
    wchar_t name[200], path[1400], **files = NULL;
    int count = 0, alloc = 0;
    swprintf(name, 200, L"%ls.wav", base);
    swprintf(path, 1400, L"%ls\\%ls", folder, name);

    size_t length = wcslen(folder);
    wchar_t *pattern = malloc((length + 3) * sizeof *pattern);
    if (!pattern) return 0;
    swprintf(pattern, length + 3, L"%ls\\*", folder);

    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_audio_name(entry.cFileName)) continue;
            if (!stems_collide(name, entry.cFileName)) continue;

            if (count == alloc) {
                int grown = alloc ? alloc * 2 : 8;
                wchar_t **more = realloc(files, (size_t)grown * sizeof *more);
                if (!more) break;
                files = more;
                alloc = grown;
            }

            size_t fileLength = length + wcslen(entry.cFileName) + 2;
            wchar_t *file = malloc(fileLength * sizeof *file);
            if (!file) continue;
            swprintf(file, fileLength, L"%ls\\%ls", folder, entry.cFileName);
            files[count++] = file;
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }

    char *joined = count ? calloc((size_t)count, 1) : NULL;
    float *mix = calloc(frames ? (size_t)frames : 1, sizeof *mix);
    drwav_uint64 total = frames;
    int target = -1;

    if (mix) {
        if (count && joined) {
            for (int i = 0; i < count; i++) {
                Track old;
                if (decode_track(&old, files[i]) != 0) continue;
                if (old.rate != rate) {
                    log_trace("%ls is at %u Hz, kept apart from %ls\n", files[i], old.rate, name);
                    free(old.samples);
                    continue;
                }
                if (!mix_track(&mix, &total, &old)) {
                    free(old.samples);
                    continue;
                }
                free(old.samples);
                joined[i] = 1;

                if (!_wcsicmp(files[i], path)) target = i;
                else if (target < 0 && !_wcsicmp(wcsrchr(files[i], L'.'), L".wav")) target = i;
            }
        }
        if (clearEnd > clearBegin)
            crossfade_take(mix, total, NULL, 0, clearBegin, clearEnd, rate);
        crossfade_take(mix, total, take, frames, cutBegin, cutEnd, rate);
    }

    const wchar_t *out = target >= 0 ? files[target] : path;
    wchar_t temp[1420];
    swprintf(temp, 1420, L"%ls.tmp", out);

    int ok = (!count || (mix && joined)) && write_wav(temp, mix, total, rate);
    free(mix);
    if (ok && !replace_stem(temp, out)) {
        log_error("Could not replace '%ls' (error %lu).\n", out, GetLastError());
        DeleteFileW(temp);
        ok = 0;
    }

    for (int i = 0; i < count; i++) {
        if (ok && joined && joined[i] && i != target && !delete_stem(files[i]))
            log_error("Could not delete '%ls' (error %lu).\n", files[i], GetLastError());
        free(files[i]);
    }
    free(files);
    free(joined);
    if (!ok) return 0;

    if (target >= 0) log_trace("merged the take into %ls\n", out);
    return 1;
}

static void save_recording(const wchar_t *base, TakeChunk *first, drwav_uint64 frames, unsigned rate,
                           double begin, double end, double patternFrom, double patternTo,
                           const wchar_t *stems, int shared, double lead, double origin,
                           double clearFromMs, double clearToMs,
                           int looped, double loopStart, double loopEnd)
{
    wchar_t folder[1200];

    if (shared) wcscpy(folder, stems);
    else {
        SYSTEMTIME at;
        wchar_t stamp[40], project[512];
        GetLocalTime(&at);
        swprintf(stamp, 40, L"%04d-%02d-%02d-%02d-%02d-%02d",
                 at.wYear, at.wMonth, at.wDay, at.wHour, at.wMinute, at.wSecond);
        for (int attempt = 1; attempt < 100; attempt++) {
            if (attempt == 1) swprintf(project, 512, L"%ls\\[%ls]", RATING_PROJECTS, stamp);
            else swprintf(project, 512, L"%ls\\[%ls-%d]", RATING_PROJECTS, stamp, attempt);
            if (GetFileAttributesW(project) == INVALID_FILE_ATTRIBUTES) break;
        }
        swprintf(folder, 1200, L"%ls\\[stems]", project);
        make_folders(folder);
    }

    double before = shared && lead + begin < origin ? origin - lead : 0.0;
    double placed = before > 0.0 ? lead : origin;
    double pad = shared ? lead - placed : 0.0;

    drwav_uint64 padFrames = pad > 0.0 ? (drwav_uint64)llround(pad * (double)rate) : 0;
    drwav_uint64 skipFrames = 0;
    if (pad < 0.0) {
        skipFrames = (drwav_uint64)llround(-pad * (double)rate);
        drwav_uint64 silent = (drwav_uint64)llround(begin * (double)rate);
        if (skipFrames > silent) skipFrames = silent;
    }

    log_trace("placing %ls at lead %.3fs, origin %.3fs, spanning %.3fs to %.3fs\n",
              base, lead, placed, lead + begin - placed, lead + end - placed);

    /* The pattern's span is on the analyzer's clock, which need not start with the cue:
       the incoming pattern's start is where its take starts in the stem. */
    double cutFrom = (lead - placed) * (double)rate;
    double cutTo = cutFrom + (patternTo - patternFrom) / 1000.0 * (double)rate;
    drwav_uint64 cutBegin = cutFrom > 0.0 ? (drwav_uint64)llround(cutFrom) : 0;
    drwav_uint64 cutEnd = cutTo > 0.0 ? (drwav_uint64)llround(cutTo) : 0;
    double clearFrom = (clearFromMs - placed * 1000.0) * (double)rate / 1000.0;
    double clearTo = (clearToMs - placed * 1000.0) * (double)rate / 1000.0;
    drwav_uint64 clearBegin = clearFrom > 0.0 ? (drwav_uint64)llround(clearFrom) : 0;
    drwav_uint64 clearEnd = clearTo > 0.0 ? (drwav_uint64)llround(clearTo) : 0;

    drwav_uint64 length;
    float *audio = take_audio(first, frames, padFrames, skipFrames, &length);
    if (!audio) {
        log_error("Could not hold the take in memory.\n");
        return;
    }

    if (looped) {
        double from = (loopStart - placed) * (double)rate;
        double to = (loopEnd - placed) * (double)rate;
        drwav_uint64 loopBegin = from > 0.0 ? (drwav_uint64)llround(from) : 0;
        drwav_uint64 loopEndFrame = to > 0.0 ? (drwav_uint64)llround(to) : 0;

        if (loopBegin > cutBegin) cutBegin = loopBegin;
        if (loopEndFrame < cutEnd) cutEnd = loopEndFrame;
        if (cutEnd > length) cutEnd = length;
        if (cutBegin >= length || cutEnd <= cutBegin) {
            log_trace("take does not meet the loop; not written\n");
            free(audio);
            return;
        }
        memset(audio, 0, (size_t)cutBegin * sizeof *audio);
        memset(audio + cutEnd, 0, (size_t)(length - cutEnd) * sizeof *audio);
        clearBegin = clearEnd = 0;
        clearFromMs = clearToMs = 0.0;
    }

    if (before > 0.0) pad_stems(folder, before);

    if (merge_stem(folder, base, audio, length, rate, cutBegin, cutEnd, clearBegin, clearEnd)) {
        double shifted = shared && (before > 0.0 || clearToMs > clearFromMs) ? shift_stems(folder) : 0.0;
        double finalOrigin = placed + shifted;
        if (shared) {
            /* The first stem's leading silence starts at the origin, so the transcript
               moves with it. */
            transcript_shift(-finalOrigin * 1000.0);
            clearFromMs -= finalOrigin * 1000.0;
            clearToMs -= finalOrigin * 1000.0;
        }
        if (before > 0.0 && songLoopSet) { songLoop[0] -= finalOrigin; songLoop[1] -= finalOrigin; }
        wchar_t sound[STEM_NAME];
        double songFrom = shared ? (lead - finalOrigin) * 1000.0 : 0.0;
        double songTo = songFrom + (patternTo - patternFrom);
        if (looped) {
            songFrom = (placed + (double)cutBegin / (double)rate - finalOrigin) * 1000.0;
            songTo = (placed + (double)cutEnd / (double)rate - finalOrigin) * 1000.0;
        }

        stamp_project(folder);
        log_trace("recorded %ls\n", base);
        swprintf(sound, STEM_NAME, L"%ls.wav", base);
        if (songFrom < 0.0) songFrom = 0.0;
        if (songTo < 0.0) songTo = 0.0;
        if (shared && clearToMs > clearFromMs)
            transcript_rewrite(sound, clearFromMs, clearToMs, 0);
        if (songTo > songFrom) transcript_rewrite(sound, songFrom, songTo, 1);
        save_song();
        if (before > 0.0 && songLoopSet) publish_song_loop(stems, -finalOrigin);
        if (!shared) spawn_stems(folder, 0);
    } else if (before > 0.0) pad_stems(folder, -before);
    free(audio);
}

static void free_take(TakeChunk *first)
{
    for (TakeChunk *chunk = first; chunk;) {
        TakeChunk *next = chunk->next;
        free(chunk->samples);
        free(chunk);
        chunk = next;
    }
}

static void recording_discard(void)
{
    if (!recording.active) return;

    EnterCriticalSection(&recordingLock);
    if (!recording.active) {
        LeaveCriticalSection(&recordingLock);
        return;
    }
    recording.active = 0;
    TakeChunk *first = recording.first;
    int jamming = recording.jamming;
    recording.first = recording.last = NULL;
    recording.frames = 0;
    recording.offset = 0;
    recording.head = 0;
    recording.anchor = 0.0;
    LeaveCriticalSection(&recordingLock);

    if (jamming && cue) InterlockedDecrement(&cue->recording);
    free_take(first);
}

/* Copies a span out of the kept audio, skipping the consumed frames and the frames
   before the span. */
static TakeChunk *recording_range(TakeChunk *first, drwav_uint64 head, drwav_uint64 skip,
                                  drwav_uint64 count)
{
    TakeChunk *out = malloc(sizeof *out);
    float *samples = count ? malloc((size_t)count * sizeof *samples) : NULL;

    if (!out || !samples) {
        free(out);
        free(samples);
        return NULL;
    }
    out->next = NULL;
    out->frames = (size_t)count;
    out->samples = samples;

    size_t firstChunk = (size_t)head;
    drwav_uint64 done = 0;
    for (TakeChunk *chunk = first; chunk && done < count; chunk = chunk->next) {
        size_t avail = chunk->frames - firstChunk;
        firstChunk = 0;
        if (skip >= avail) {
            skip -= avail;
            continue;
        }
        size_t start = (size_t)skip;
        skip = 0;
        size_t take = chunk->frames - start;
        if (take > count - done) take = (size_t)(count - done);
        memcpy(samples + done, chunk->samples + start, take * sizeof *samples);
        done += take;
    }
    if (done < count) {
        free(out->samples);
        free(out);
        return NULL;
    }
    return out;
}

static void recording_trim(double keep)
{
    if (!recording.active) return;

    EnterCriticalSection(&recordingLock);
    if (recording.active && recording.rate && recording.first) {
        double ahead = keep - recording.anchor;
        drwav_uint64 drop = ahead > 0.0
                          ? (drwav_uint64)llround(ahead * (double)recording.rate / 1000.0) : 0;

        if (drop > recording.frames) drop = recording.frames;
        drwav_uint64 left = drop;
        while (left && recording.first) {
            size_t avail = recording.first->frames - (size_t)recording.head;
            if (left < avail) {
                recording.head += left;
                left = 0;
            } else {
                left -= avail;
                TakeChunk *dead = recording.first;
                recording.first = dead->next;
                if (!recording.first) recording.last = NULL;
                free(dead->samples);
                free(dead);
                recording.head = 0;
            }
        }
        recording.frames -= drop;
        recording.offset += drop;
        recording.anchor += (double)drop * 1000.0 / (double)recording.rate;
    }
    LeaveCriticalSection(&recordingLock);
}

/* Where a take sits in the song: the pass it overlaps most, as a position in its stem
   file. */
static double song_placement(double offset, unsigned rate, drwav_uint64 frames, double length)
{
    double lead = 0.0;
    if (length > 0.0) {
        double phase = offset / (double)rate;
        double duration = (double)frames / (double)rate;
        int pass = 0;
        double best = 0.0;

        for (int k = 0; k < 64; k++) {
            double passBegin = (double)k * length, passEnd = passBegin + length;
            double from = phase > passBegin ? phase : passBegin;
            double to = phase + duration < passEnd ? phase + duration : passEnd;
            if (to > from) {
                if (to - from > best) {
                    best = to - from;
                    pass = k;
                }
            } else if (best > 0.0) break;
        }

        lead = phase - (double)pass * length;
    }
    return lead;
}

/* A static solo re-cut of one incumbent member's summed stems, kept until one of its
   stem files changes. The cache means an unchanged member is scanned once, not once
   per challenger. */
typedef struct {
    wchar_t *member;
    ULONGLONG signature;
    PatternSpan *patterns;
    int count, alloc;
} StemScan;

static StemScan *stemScans;
static int stemScanCount, stemScanAlloc;

static void stem_scan_clear(void)
{
    for (int i = 0; i < stemScanCount; i++) {
        free(stemScans[i].member);
        free(stemScans[i].patterns);
    }
    free(stemScans);
    stemScans = NULL;
    stemScanCount = stemScanAlloc = 0;
}

static void stem_scan_add(StemScan *scan, const PatternSpan *span)
{
    if (!(span->to > span->from)) return;
    if (scan->count == scan->alloc) {
        int grown = scan->alloc ? scan->alloc * 2 : 16;
        PatternSpan *bigger = realloc(scan->patterns, (size_t)grown * sizeof *bigger);
        if (!bigger) return;
        scan->patterns = bigger;
        scan->alloc = grown;
    }
    scan->patterns[scan->count++] = *span;
}

static int compare_wide_paths(const void *a, const void *b)
{
    const wchar_t *const *pa = a, *const *pb = b;
    return _wcsicmp(*pa, *pb);
}

static ULONGLONG stem_scan_signature(wchar_t **files, int count)
{
    ULONGLONG hash = 1469598103934665603ULL;

    qsort(files, (size_t)count, sizeof *files, compare_wide_paths);
    for (int i = 0; i < count; i++) {
        for (const wchar_t *p = files[i]; *p; p++) {
            hash ^= (unsigned short)*p;
            hash *= 1099511628211ULL;
        }
        hash ^= 0x2f;
        hash *= 1099511628211ULL;
        hash ^= written_time(files[i]);
        hash *= 1099511628211ULL;
    }
    hash ^= (ULONGLONG)count;
    return hash * 1099511628211ULL;
}

/* Runs the instrument member's solo group over the whole summed stems faster than real
   time: its own lag curve histogram gives each segment, its own accumulated flux
   history scores each peak, and pattern_tick cuts the patterns it overlaps, on the
   song's millisecond timeline. */
static StemScan *stem_scan(const wchar_t *memberName, wchar_t **files, int count)
{
    ULONGLONG signature = stem_scan_signature(files, count);
    StemScan *scan = NULL;
    int existing = -1;

    for (int i = 0; i < stemScanCount; i++)
        if (!_wcsicmp(stemScans[i].member, memberName)) {
            if (stemScans[i].signature == signature) return &stemScans[i];
            existing = i;
            break;
        }

    Track track;
    memset(&track, 0, sizeof track);
    for (int i = 0; i < count; i++) {
        Track part;

        if (decode_track(&part, files[i]) != 0) continue;
        if (!track.rate) {
            track.rate = part.rate;
            track.channels = 1;
        }
        if (part.frames && part.channels) {
            drwav_uint64 frames = part.rate == track.rate ? part.frames
                : (part.frames * (drwav_uint64)track.rate + part.rate - 1) / part.rate;

            if (frames > track.frames) {
                float *grown = realloc(track.samples, (size_t)frames * sizeof *grown);

                if (grown) {
                    memset(grown + track.frames, 0, (size_t)(frames - track.frames) * sizeof *grown);
                    track.samples = grown;
                    track.frames = frames;
                }
            }
            if (track.samples) {
                drwav_uint64 count = frames < track.frames ? frames : track.frames;

                for (drwav_uint64 at = 0; at < count; at++) {
                    drwav_uint64 source = part.rate == track.rate ? at
                        : (at * (drwav_uint64)part.rate) / track.rate;
                    size_t index;
                    float value;

                    if (source >= part.frames) continue;
                    index = (size_t)source * part.channels;
                    value = part.samples[index];
                    if (part.channels > 1) value = (value + part.samples[index + 1]) * 0.5f;
                    track.samples[at] += value;
                }
            }
        }
        free(part.samples);
    }
    if (!track.rate || !track.frames || !track.samples) {
        free(track.samples);
        return NULL;
    }

    int rate = (int)track.rate;
    int step = rate / 10;
    int hop = rate / 1000;
    if (step < 1) step = 1;
    if (hop < 1) hop = 1;

    SelfSimilarity *module = ss_create(1);
    int member = module ? ss_add(module) : -1;
    TransientAnalyzer *analyzer = analyzer_create(1.0, NULL, NULL, NULL, NULL,
                                                   RATING_WINDOW_MS, RATING_BANDS);
    ChunkAnalysisResult *chunk = calloc(1, sizeof *chunk);
    float *block = calloc((size_t)step, sizeof *block);
    RatingPeak *marks = NULL;
    int markCount = 0, markAlloc = 0;
    Pattern pat;

    memset(&pat, 0, sizeof pat);
    if (analyzer) analyzer_set_sample_rate(analyzer, rate);

    if (module && member >= 0 && analyzer && chunk && block) {
        long long analyzed = 0;
        drwav_uint64 blocks = track.frames ? (track.frames + (drwav_uint64)step - 1) / (drwav_uint64)step : 0;
        drwav_uint64 total = blocks + 4;

        if (existing >= 0) {
            scan = &stemScans[existing];
            free(scan->patterns);
            scan->patterns = NULL;
            scan->count = scan->alloc = 0;
            scan->signature = signature;
        } else {
            if (stemScanCount == stemScanAlloc) {
                int grown = stemScanAlloc ? stemScanAlloc * 2 : 8;
                StemScan *bigger = realloc(stemScans, (size_t)grown * sizeof *bigger);
                if (!bigger) goto done;
                stemScans = bigger;
                stemScanAlloc = grown;
            }
            scan = &stemScans[stemScanCount];
            memset(scan, 0, sizeof *scan);
            scan->member = malloc((wcslen(memberName) + 1) * sizeof *scan->member);
            if (!scan->member) {
                scan = NULL;
                goto done;
            }
            wcscpy(scan->member, memberName);
            scan->signature = signature;
            stemScanCount++;
        }

        for (drwav_uint64 b = 0; b < total; b++) {
            drwav_uint64 at = b * (drwav_uint64)step;

            memset(block, 0, (size_t)step * sizeof *block);
            for (int i = 0; i < step; i++) {
                drwav_uint64 frame = at + (drwav_uint64)i;
                size_t index;
                float value;

                if (frame >= track.frames) break;
                index = (size_t)frame * track.channels;
                value = track.samples[index];
                if (track.channels > 1) value = (value + track.samples[index + 1]) * 0.5f;
                block[i] = value;
            }

            SsReading song;
            int found;
            RatingReading reading;
            int block_start = (int)(analyzed / hop);
            int start = block_start - RATING_ANALYZER_DELAY;

            ss_push(module, member, block, step, rate);
            ss_tick(module);
            found = ss_read(module, member, &song);
            if (found) song.segment = round(song.segment);
            analyzer_analyze_chunk(analyzer, block, step, rate, 0, start, chunk);
            analyzed += step;
            reading.segment = found ? song.segment : 0.0;
            reading.at = (double)analyzed * 1000.0 / (double)rate;
            rating_mark(&marks, &markCount, &markAlloc, chunk, 0.0);
            pattern_tick(&pat, &reading, marks, markCount, NULL, -1);
            if (pat.fresh) {
                pat.fresh = 0;
                stem_scan_add(scan, &pat.done);
            }
        }
        if (pat.active) {
            pattern_finish(&pat);
            stem_scan_add(scan, &pat.done);
        }
        log_trace("scanned member %ls: %d patterns\n", memberName, scan->count);
    }

done:
    ss_destroy(module);
    analyzer_destroy(analyzer);
    free(chunk);
    free(block);
    free(marks);
    free(track.samples);
    return scan;
}

static void free_stem_files(wchar_t **files, int count)
{
    for (int i = 0; i < count; i++) free(files[i]);
    free(files);
}

static int incumbent_files(const wchar_t *folder, const wchar_t *name,
                           wchar_t ***outFiles, int *present)
{
    *outFiles = NULL;
    *present = 0;

    size_t length = wcslen(folder);
    wchar_t *findPath = malloc((length + 3) * sizeof *findPath);
    if (!findPath) return 0;
    swprintf(findPath, length + 3, L"%ls\\*", folder);

    wchar_t **files = NULL;
    int count = 0, alloc = 0, total = 0;
    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(findPath, &entry);
    free(findPath);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_audio_name(entry.cFileName))
                continue;
            total++;
            if (!stems_collide(name, entry.cFileName)) continue;

            if (count == alloc) {
                int grown = alloc ? alloc * 2 : 8;
                wchar_t **more = realloc(files, (size_t)grown * sizeof *more);
                if (!more) continue;
                files = more;
                alloc = grown;
            }
            size_t fileLength = length + wcslen(entry.cFileName) + 2;
            wchar_t *file = malloc(fileLength * sizeof *file);
            if (!file) continue;
            swprintf(file, fileLength, L"%ls\\%ls", folder, entry.cFileName);
            files[count++] = file;
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }

    *outFiles = files;
    *present = total;
    return count;
}

/* Whether a stem holds audio above the silence floor between two times. A missing
   or failed read counts as audio so the contest still runs as before. */
static int stem_span_has_audio(const wchar_t *path, double from, double to)
{
    if (!(to > from)) return 0;

    drwav wav;
    if (drwav_init_file_w(&wav, path, NULL)) {
        unsigned rate = wav.sampleRate, channels = wav.channels;
        drwav_uint64 total = wav.totalPCMFrameCount;
        int found = 0;

        if (!rate || !channels || channels > 64) {
            drwav_uninit(&wav);
            return 1;
        }
        drwav_uint64 start = from > 0.0 ? (drwav_uint64)floor(from * (double)rate) : 0;
        drwav_uint64 end = (drwav_uint64)ceil(to * (double)rate);
        if (end > total) end = total;
        if (start < end) {
            if (!drwav_seek_to_pcm_frame(&wav, start)) {
                drwav_uninit(&wav);
                return 1;
            }
            float *block = malloc(4096u * channels * sizeof *block);
            if (!block) {
                drwav_uninit(&wav);
                return 1;
            }
            drwav_uint64 at = start;
            while (at < end && !found) {
                drwav_uint64 want = end - at < 4096 ? end - at : 4096;
                drwav_uint64 got = drwav_read_pcm_frames_f32(&wav, want, block);
                if (!got) {
                    found = 1;
                    break;
                }
                size_t values = (size_t)got * channels;
                for (size_t i = 0; i < values; i++)
                    if (fabsf(block[i]) > TASTE_GATE) {
                        found = 1;
                        break;
                    }
                at += got;
            }
            free(block);
        }
        drwav_uninit(&wav);
        return found;
    }

    Track track;
    memset(&track, 0, sizeof track);
    if (decode_track(&track, path) != 0) return 1;
    int found = 0;
    if (track.rate && track.channels) {
        drwav_uint64 start = from > 0.0
            ? (drwav_uint64)floor(from * (double)track.rate) : 0;
        drwav_uint64 end = (drwav_uint64)ceil(to * (double)track.rate);
        if (end > track.frames) end = track.frames;
        for (drwav_uint64 at = start; at < end && !found; at++)
            for (unsigned c = 0; c < track.channels; c++)
                if (fabsf(track.samples[(size_t)at * track.channels + c]) > TASTE_GATE) {
                    found = 1;
                    break;
                }
    } else found = 1;
    free(track.samples);
    return found;
}

static int incumbent_span_silent(wchar_t **files, int count, double from, double to)
{
    for (int i = 0; i < count; i++)
        if (stem_span_has_audio(files[i], from, to)) return 0;
    return 1;
}

/* Copies a finished pattern's take out of the live recording, so the crucible can
   write it without holding up the rating thread. */
static void recording_finish(const PatternSpan *pattern)
{
    if (!recording.active) return;
    /* A pattern's span is whole segments of the length it was cut on, so one that
       holds less than a whole segment has nothing to write. */
    if (pattern->to - pattern->from < pattern->segment) {
        log_trace("the pattern held less than one segment; not written\n");
        return;
    }

    CrucibleTake *job = calloc(1, sizeof *job);
    if (!job) return;

    EnterCriticalSection(&recordingLock);
    if (recording.active && recording.rate && recording.first && recording.frames) {
        double startMs = (pattern->from - recording.anchor) * (double)recording.rate / 1000.0;
        double endMs = (pattern->to - recording.anchor) * (double)recording.rate / 1000.0;
        drwav_uint64 start = startMs > 0.0 ? (drwav_uint64)llround(startMs) : 0;
        drwav_uint64 end = endMs > 0.0 ? (drwav_uint64)llround(endMs) : 0;

        if (start > recording.frames) start = recording.frames;
        if (end > recording.frames) end = recording.frames;
        if (end > start) {
            job->rate = recording.rate;
            job->frames = end - start;
            job->offset = recording.offset + start;
            job->first = recording_range(recording.first, recording.head, start, job->frames);
            if (!job->first) job->frames = 0;
            else {
                /* The take's file name carries its sound, so a collision can be read
                   before the file exists. */
                recording_name(job->base, 160);
                recording_name(job->name, 200);
                wcscat(job->name, L".wav");
            }
        }
    }
    LeaveCriticalSection(&recordingLock);

    if (!job->frames || !job->rate) {
        free_take(job->first);
        free(job);
        return;
    }

    job->pattern = *pattern;
    job->shared = stems_instance(job->stems, 1024);
    job->loopLength = cue ? cue->length : 0.0;
    job->loopStart = cue ? cue->start : 0.0;
    job->looped = job->shared && cue && cue->looped;
    if (job->shared)
        wcsncpy(job->key, job->stems, sizeof job->key / sizeof *job->key - 1);
    else
        swprintf(job->key, sizeof job->key / sizeof *job->key, L"solo:%lu",
                 (unsigned long)GetCurrentProcessId());
    const char *report = ratingReport ? report_session_folder(ratingReport) : "";
    if (report && report[0]) snprintf(job->report, sizeof job->report, "%s", report);
    crucible_push(job);
}

/* A take holds one pattern's span. The challenger's pattern rating is its cut
   pattern rating. Every colliding incumbent stem is re-cut from its audio into
   dynamic incumbent patterns, the incumbent span is the union of the challenger and
   every overlapping incumbent pattern, and the contest is the challenger's pattern
   rating against that span's mean segment pattern rating. */
static void crucible_process(CrucibleTake *job)
{
    TakeChunk *first = job->first;
    drwav_uint64 frames = job->frames, offset = job->offset;
    unsigned rate = job->rate;
    const PatternSpan *pattern = &job->pattern;
    const wchar_t *name = job->name;
    const wchar_t *stems = job->stems;
    int shared = job->shared;

    if (!frames || !rate) {
        free_take(first);
        return;
    }

    /* A take with nothing above the noise floor is dropped here too, before the
       crucible reads it. */
    double begin, end;
    if (!take_span(first, frames, rate, 0, &begin, &end)) {
        crucible_say(job, "dropped, silent");
        log_trace("take was silent; not written\n");
        free_take(first);
        return;
    }

    double lead = shared ? job->loopStart + song_placement((double)offset, rate, frames, job->loopLength) : 0.0;
    wchar_t **files = NULL;
    int present = 0;
    int fileCount = shared ? incumbent_files(stems, name, &files, &present) : 0;
    int hasStems = present > 0;
    double origin = shared && !hasStems ? lead + begin : 0.0;
    double duration = (pattern->to - pattern->from) / 1000.0;
    int silent = fileCount && incumbent_span_silent(files, fileCount, lead - origin,
                                                     lead - origin + duration);
    double songFrom = (lead - origin) * 1000.0;
    double songTo = songFrom + (pattern->to - pattern->from);

    double challenger = pattern->patternRating;
    double spanFrom = songFrom, spanTo = songTo;
    double clearFromMs = 0.0, clearToMs = 0.0;
    int contested = 0;

    log_trace("take of %ls holds %.3fs to %.3fs at %.3fs to %.3fs in the song, pattern rating %.3f\n",
              name, pattern->from / 1000.0, pattern->to / 1000.0, songFrom / 1000.0, songTo / 1000.0,
              challenger);

    /* The incumbent patterns are not the transcript's entries: the member's colliding
       stems are summed and cut again from that audio, on the stem timeline. */
    PatternSpan *candidates = NULL;
    int candidateCount = 0, candidateAlloc = 0;
    if (shared && fileCount && !silent) {
        free_stem_files(files, fileCount);
        files = NULL;
        fileCount = 0;
        merge_collisions(stems);
        fileCount = incumbent_files(stems, name, &files, &present);
        double originMs = origin * 1000.0;
        StemScan *scan = fileCount ? stem_scan(name, files, fileCount) : NULL;
        if (fileCount && !scan) {
            log_error("Could not re-cut incumbent member %ls; not written.\n", name);
            free_stem_files(files, fileCount);
            free_take(first);
            return;
        }
        if (scan) {
            log_trace("  incumbent member %ls holds %d redetermined patterns\n",
                      name, scan->count);
            for (int s = 0; s < scan->count; s++) {
                if (candidateCount == candidateAlloc) {
                    int grown = candidateAlloc ? candidateAlloc * 2 : 16;
                    PatternSpan *bigger = realloc(candidates, (size_t)grown * sizeof *bigger);
                    if (!bigger) break;
                    candidates = bigger;
                    candidateAlloc = grown;
                }
                candidates[candidateCount] = scan->patterns[s];
                candidates[candidateCount].from -= originMs;
                candidates[candidateCount].to -= originMs;
                candidateCount++;
            }
        }
    }
    if (files) free_stem_files(files, fileCount);

    for (;;) {
        double nextFrom = spanFrom, nextTo = spanTo;
        int touched = 0;

        for (int c = 0; c < candidateCount; c++) {
            const PatternSpan *p = &candidates[c];

            if (!(p->from < spanTo && spanFrom < p->to)) continue;
            touched = 1;
            if (p->from < nextFrom) nextFrom = p->from;
            if (p->to > nextTo) nextTo = p->to;
        }
        if (!touched) break;
        contested = 1;
        if (nextFrom == spanFrom && nextTo == spanTo) break;
        spanFrom = nextFrom;
        spanTo = nextTo;
    }

    int segmentCount = 0;
    double incumbentSum = 0.0;
    for (int c = 0; c < candidateCount; c++) {
        const PatternSpan *p = &candidates[c];

        if (!(p->from < spanTo && spanFrom < p->to) || p->segments <= 0) continue;
        incumbentSum += p->patternRating * (double)p->segments;
        segmentCount += p->segments;
    }
    double incumbent = segmentCount ? incumbentSum / (double)segmentCount : 0.0;

    if (contested) {
        log_trace("incumbent span %.3fs to %.3fs, span rating %.3f over %d segments: challenger %.3f\n",
                  spanFrom / 1000.0, spanTo / 1000.0, incumbent, segmentCount, challenger);
        if (challenger <= incumbent) {
            crucible_say(job, "fails, challenger %.3f vs incumbent %.3f", challenger, incumbent);
            log_trace("the challenger did not hold against the incumbent span; not written\n");
            free(candidates);
            free_take(first);
            return;
        }
        crucible_say(job, "succeeds, challenger %.3f vs incumbent %.3f", challenger, incumbent);
        clearFromMs = spanFrom;
        clearToMs = spanTo;
    } else {
        crucible_say(job, "succeeds, challenger %.3f vs no incumbent", challenger);
        if (silent)
            log_trace("the challenger span is silent in the incumbent stem; written without a contest\n");
        else log_trace("nothing over the take, written without a contest\n");
    }

    free(candidates);
    save_recording(job->base, first, frames, rate, begin, end, pattern->from, pattern->to,
                   stems, shared, lead, origin, clearFromMs, clearToMs,
                   job->looped, job->loopStart, job->loopStart + job->loopLength);
    free_take(first);
}

static volatile LONG crucibleClients;
static int crucibleSawClient, crucibleClosing;
static char crucibleReport[1024];
static wchar_t cruciblePipeName[96], crucibleKey[1200];

static DWORD WINAPI crucible_reader(void *parameter)
{
    HANDLE pipe = parameter;

    for (;;) {
        CrucibleWire wire;

        if (!crucible_read_all(pipe, &wire, sizeof wire)) break;
        if (wire.magic != CRUCIBLE_MAGIC || !wire.rate || !wire.frames ||
            wire.frames > (drwav_uint64)(SIZE_MAX / sizeof(float))) break;

        CrucibleTake *job = calloc(1, sizeof *job);
        if (!job) break;
        job->frames = wire.frames;
        job->offset = wire.offset;
        job->rate = wire.rate;
        job->pattern = wire.pattern;
        job->shared = wire.shared != 0;
        job->looped = wire.looped != 0;
        job->loopLength = wire.loopLength;
        job->loopStart = wire.loopStart;
        wcsncpy(job->base, wire.base, sizeof job->base / sizeof *job->base - 1);
        wcsncpy(job->name, wire.name, sizeof job->name / sizeof *job->name - 1);
        wcsncpy(job->stems, wire.stems, sizeof job->stems / sizeof *job->stems - 1);
        memcpy(job->report, wire.report, sizeof job->report);
        job->report[sizeof job->report - 1] = 0;

        drwav_uint64 remaining = wire.frames;
        TakeChunk **tail = &job->first;
        int failed = 0;
        while (remaining) {
            size_t count = remaining > TAKE_CHUNK ? TAKE_CHUNK : (size_t)remaining;
            TakeChunk *chunk = malloc(sizeof *chunk);
            float *samples = malloc(count * sizeof *samples);

            if (!chunk || !samples) {
                free(chunk);
                free(samples);
                failed = 1;
                break;
            }
            if (!crucible_read_all(pipe, samples, count * sizeof *samples)) {
                free(chunk);
                free(samples);
                failed = 1;
                break;
            }
            chunk->next = NULL;
            chunk->frames = count;
            chunk->samples = samples;
            *tail = chunk;
            tail = &chunk->next;
            remaining -= count;
        }
        if (failed) {
            free_take(job->first);
            free(job);
            break;
        }

        EnterCriticalSection(&crucibleSayLock);
        EnterCriticalSection(&crucibleLock);
        if (crucibleTail) crucibleTail->next = job;
        else crucibleHead = job;
        crucibleTail = job;
        int queued = ++crucibleCount;
        LeaveCriticalSection(&crucibleLock);
        crucible_say(job, "enters, %d in queue", queued);
        LeaveCriticalSection(&crucibleSayLock);
        SetEvent(crucibleWake);

        unsigned char ack = 1;
        if (!crucible_write_all(pipe, &ack, 1)) break;
    }

    CloseHandle(pipe);
    EnterCriticalSection(&crucibleLock);
    if (crucibleClients > 0) crucibleClients--;
    LeaveCriticalSection(&crucibleLock);
    SetEvent(crucibleWake);
    return 0;
}

static DWORD WINAPI crucible_listener(void *unused)
{
    (void)unused;

    for (;;) {
        HANDLE pipe = CreateNamedPipeW(cruciblePipeName, PIPE_ACCESS_DUPLEX,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                           PIPE_REJECT_REMOTE_CLIENTS,
                                       PIPE_UNLIMITED_INSTANCES, 1u << 20, 1u << 20, 0, NULL);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(50);
            continue;
        }

        BOOL connected = ConnectNamedPipe(pipe, NULL);
        if (!connected && GetLastError() == ERROR_PIPE_CONNECTED) connected = TRUE;
        if (!connected) {
            CloseHandle(pipe);
            continue;
        }

        EnterCriticalSection(&crucibleLock);
        if (crucibleClosing) {
            LeaveCriticalSection(&crucibleLock);
            CloseHandle(pipe);
            return 0;
        }
        crucibleClients++;
        crucibleSawClient = 1;
        LeaveCriticalSection(&crucibleLock);
        SetEvent(crucibleWake);

        HANDLE thread = CreateThread(NULL, 0, crucible_reader, pipe, 0, NULL);
        if (thread) CloseHandle(thread);
        else {
            CloseHandle(pipe);
            EnterCriticalSection(&crucibleLock);
            if (crucibleClients > 0) crucibleClients--;
            LeaveCriticalSection(&crucibleLock);
            SetEvent(crucibleWake);
        }
    }
    return 0;
}

static DWORD WINAPI crucible_service(void *unused)
{
    (void)unused;

    for (;;) {
        WaitForSingleObject(crucibleWake, INFINITE);
        for (;;) {
            EnterCriticalSection(&crucibleLock);
            CrucibleTake *job = crucibleHead;
            if (job) {
                crucibleHead = job->next;
                if (!crucibleHead) crucibleTail = NULL;
                crucibleCount--;
            }
            int stop = !job && crucibleSawClient && crucibleClients == 0;
            if (stop) crucibleClosing = 1;
            LeaveCriticalSection(&crucibleLock);
            if (!job) {
                if (stop) return 0;
                break;
            }
            if (job->report[0])
                snprintf(crucibleReport, sizeof crucibleReport, "%s", job->report);
            crucible_run(job);
        }
    }
}

static void crucible_copy_log(const char *folder)
{
    wchar_t target[1200], logWide[512], dest[1600], *slash;

    if (!folder[0] || !logPath[0]) return;
    if (!MultiByteToWideChar(CP_UTF8, 0, folder, -1, target, 1200)) return;
    if (!MultiByteToWideChar(CP_ACP, 0, logPath, -1, logWide, 512)) return;
    slash = wcsrchr(logWide, L'\\');
    const wchar_t *name = slash ? slash + 1 : logWide;
    if (swprintf(dest, sizeof dest / sizeof *dest, L"%ls\\%ls", target, name) < 0) return;

    if (CopyFileW(logWide, dest, FALSE)) {
        fprintf(consoleOut, "crucible: log copied to report folder\n");
        fflush(consoleOut);
    } else {
        fprintf(consoleErr, "crucible: could not copy log to '%ls' (error %lu).\n",
                dest, GetLastError());
    }
}

static void place_console_window(void);

static int run_crucible_worker(const wchar_t *key)
{
    wchar_t mutexName[96];

    crucible_mutex_name(key, L"Worker", mutexName, sizeof mutexName / sizeof *mutexName);
    HANDLE single = CreateMutexW(NULL, FALSE, mutexName);
    if (!single || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (single) CloseHandle(single);
        return 0;
    }

    crucibleWorker = 1;
    consoleOut = stdout;
    consoleErr = stderr;
    setvbuf(consoleOut, NULL, _IONBF, 0);
    setvbuf(consoleErr, NULL, _IONBF, 0);
    HANDLE workerInput = GetStdHandle(STD_INPUT_HANDLE);
    if (workerInput != INVALID_HANDLE_VALUE) SetConsoleMode(workerInput, ENABLE_EXTENDED_FLAGS);
    open_error_log();
    SetConsoleTitleA("restless_virtuoso crucible");
    log_trace("crucible worker start '%ls'\n", key);
    place_console_window();

    InitializeCriticalSection(&crucibleLock);
    InitializeCriticalSection(&crucibleSayLock);
    wcsncpy(crucibleKey, key, sizeof crucibleKey / sizeof *crucibleKey - 1);
    crucibleKey[sizeof crucibleKey / sizeof *crucibleKey - 1] = 0;
    crucible_pipe_name(crucibleKey, cruciblePipeName, sizeof cruciblePipeName / sizeof *cruciblePipeName);

    if (wcsncmp(crucibleKey, L"solo:", 5)) {
        playlistMode = 1;
        playlistFolder = crucibleKey;
        open_cue();
        load_song();
        songLive = 1;
    } else {
        playlistMode = 0;
        playlistFolder = NULL;
    }

    int result = 0;
    crucibleWake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!crucibleWake) {
        log_error("Could not create the crucible queue event.\n");
        result = 1;
        goto done;
    }

    HANDLE listener = CreateThread(NULL, 0, crucible_listener, NULL, 0, NULL);
    if (!listener) {
        log_error("Could not start the crucible listener.\n");
        result = 1;
        goto done;
    }
    CloseHandle(listener);

    HANDLE service = CreateThread(NULL, 8u << 20, crucible_service, NULL, 0, NULL);
    if (!service) {
        log_error("Could not start the crucible worker thread.\n");
        result = 1;
        goto done;
    }
    WaitForSingleObject(service, INFINITE);
    CloseHandle(service);
    console_line("crucible: done");
    log_trace("crucible: done\n");

done:
    if (errorLog) {
        fflush(errorLog);
        fclose(errorLog);
        errorLog = NULL;
    }
    crucible_copy_log(crucibleReport);
    if (single) CloseHandle(single);
    return result;
}

static void recording_start(double at)
{
    int jamming = stems_instance(NULL, 0);
    double position = jamming ? ratingElapsed : 0.0;
    if (position < 0.0) position = 0.0;

    recording.number = 0;
    recording.sound[0] = 0;
    if (instrumentMode && g.soundNumber) {
        recording.number = g.soundNumber;
        sound_name(recording.sound, sizeof recording.sound);
    }

    EnterCriticalSection(&recordingLock);
    recording.rate = (unsigned)g.rate;
    recording.frames = 0;
    recording.head = 0;
    recording.anchor = at;
    recording.offset = (drwav_uint64)(position * (double)g.rate);
    recording.jamming = jamming;
    recording.active = 1;
    if (jamming && cue) InterlockedIncrement(&cue->recording);
    LeaveCriticalSection(&recordingLock);
}

/* A stems instance records nothing: its group is the recitation. Every other instance
   records the spans its own patterns cover, whichever mode it is in. */
static void rating_poll(void)
{
    wchar_t folder[1024] = L"";
    int shared = stems_instance(folder, 1024);
    int mode = playlistMode ? GROUP_RECITATION : shared ? GROUP_JAMMING : GROUP_SOLO;

    static int jamming;
    if (jamming && mode != GROUP_JAMMING) {
        recording_discard();
        InterlockedExchange(&ratingReset, 1);
    }
    jamming = mode == GROUP_JAMMING;

    int count = shared && cue ? (int)cue->stems_count : 0;
    int generation = shared && cue ? (int)cue->generation : 0;
    if (ratingThread && (mode != ratingRequestedMode ||
                         (shared && (wcscmp(folder, ratingRequestedFolder) || count != ratingRequestedStems ||
                                     generation != ratingRequestedGeneration)))) {
        ratingRequestedMode = mode;
        ratingRequestedStems = count;
        ratingRequestedGeneration = generation;
        wcsncpy(ratingRequestedFolder, folder, 1023);
        ratingRequestedFolder[1023] = 0;
        rating_request(mode, folder);
    }

    if (instrumentMode && g.soundNumber != ratingSound) {
        ratingSound = g.soundNumber;
        /* The sound that was playing ends the take it was cutting, so that take is
           finished and sent on, and the new sound waits for a rating of its own. */
        if (ratingThread) InterlockedExchange(&ratingFinish, 1);
        else recording_discard();
    }

    if (playlistMode) return;

    if (shared && cue->closing) recording_discard();
}

static double playlistElapsed;
static drwav_uint64 playlistFrames;
static double loopElapsed;               /* the position the last loop reset from */
static volatile LONG loopReported;

/* The chosen loop, in seconds from the song's origin. Both ends round inward onto
   segment lines, counted backwards from zero for a time before the origin, or outward
   when they cannot round inward. */
static void loop_bounds(double *start, double *end)
{
    double from = songLoop[0], to = songLoop[1], segment = loopSegment;

    if (segment > 0.0) {
        double inwardFrom = ceil(from / segment - 1e-9) * segment;
        double inwardTo = floor(to / segment + 1e-9) * segment;
        if (inwardFrom < inwardTo) { from = inwardFrom; to = inwardTo; }
        else {
            double outwardFrom = floor(from / segment + 1e-9) * segment;
            double outwardTo = ceil(to / segment - 1e-9) * segment;
            if (outwardFrom < outwardTo) { from = outwardFrom; to = outwardTo; }
        }
    }
    *start = from;
    *end = to;
}

/* A pass keeps the loop bounds it started with, so a segment read mid-pass does not
   move the loop until the next reset. */
static double loopPlayStart, loopPlayEnd;
static int loopPlaySet;

static void playlist_latch_loop(void)
{
    if (!songLoopSet) { loopPlaySet = 0; return; }
    loop_bounds(&loopPlayStart, &loopPlayEnd);
    loopPlaySet = 1;
}

static double loop_start(void)
{
    if (!songLoopSet) return 0.0;
    if (!loopPlaySet) playlist_latch_loop();
    return loopPlayStart;
}

/* The length a pass is played at: the chosen loop, or the song's length rounded up
   to the segment in play, so the song loops on a bar line and holds the gap as silence. */
static double loop_length(void)
{
    if (songLoopSet) {
        if (!loopPlaySet) playlist_latch_loop();
        return loopPlayEnd - loopPlayStart;
    }

    double length = playlist_length(), segment = loopSegment;

    if (!(segment > 0.0)) return length;
    return ceil(length / segment) * segment;
}

/* A take before the origin shifts the loop and the origin in the running stems
   instance too, so later takes and the song it saves use the new origin. */
static void follow_song_loop(void)
{
    if (!playlistMode || !cue || cue->pid != GetCurrentProcessId()) return;

    LONG seq = InterlockedCompareExchange(&cue->song_seq, 0, 0);
    if (seq == songLoopSeen) return;

    double from = cue->song_loop_from, to = cue->song_loop_to, origin = cue->song_origin;
    MemoryBarrier();
    if (InterlockedCompareExchange(&cue->song_seq, 0, 0) != seq) return;
    songLoopSeen = seq;

    if (!songLoopSet) return;
    double shift = from - songLoop[0];
    songLoop[0] = from;
    songLoop[1] = to;
    if (loopPlaySet) {
        loopPlayStart += shift;
        loopPlayEnd += shift;
        cue->length = loop_length();
        cue->start = loop_start();
    }
    log_trace("followed loop %.3fs to %.3fs, origin shifted %.3fs\n", from, to, origin);
    InterlockedExchange(&playlistRefresh, 1);
}

/* The chosen loop plays the stems at their song time, which may be before the origin. */
static void playlist_place_tracks(void)
{
    if (!songLoopSet) return;
    if (!loopPlaySet) playlist_latch_loop();
    double songTime = loopPlayStart + playlistElapsed;

    for (int i = 0; i < stemCount; i++) {
        Track *track = &stems[i];
        if (!track->rate) continue;
        if (songTime < 0.0) {
            track->position = 0;
            track->fraction = 0.0;
        } else {
            double at = songTime * (double)track->rate;
            track->position = (drwav_uint64)at;
            track->fraction = at - (double)track->position;
        }
    }
}

static t_crossfade_state loopFades[QUEUE_FILES][VST_MAX_OUTPUTS];
static unsigned long long loopFadeGen[QUEUE_FILES], loopFadeGeneration;
static double loopFadeFrom;
static int loopFadeOn;

static void advance_tracks(ULONGLONG frame)
{
    playlistFrames++;
    playlistElapsed = (double)playlistFrames / (double)g.rate;
    if (playlistMode && cue && cue->pid == GetCurrentProcessId()) cue->clock = (LONGLONG)frame;

    int custom = playlistMode && songLoopSet;
    int finished = 1;
    if (!custom) {
        for (int i = 0; i < stemCount; i++) {
            Track *track = &stems[i];
            if (track->position >= track->frames) continue;

            track->fraction += (double)track->rate / g.rate;
            drwav_uint64 whole = (drwav_uint64)track->fraction;
            track->fraction -= (double)whole;
            track->position += whole;
            if (track->position < track->frames) finished = 0;
        }

        /* The loop ends at the length the bar shows, which a lead change mid-loop can
           shorten, and then waits for the next bar line of the segment in play. */
        if (!finished && playlistElapsed < playlist_length()) return;
    }
    if (playlistElapsed < loop_length()) {
        if (custom) playlist_place_tracks();
        return;
    }
    loopFadeFrom = custom ? loopPlayEnd : loop_length();
    loopFadeOn = 1;
    loopFadeGeneration++;
    for (int i = 0; i < stemCount; i++) {
        stems[i].position = 0;
        stems[i].fraction = 0;
    }
    loopElapsed = playlistElapsed;
    playlistFrames = 0;
    playlistElapsed = 0.0;
    if (custom) {
        playlist_latch_loop();
        playlist_place_tracks();
    }
    send_loop_start(frame);
    InterlockedExchange(&playlistRefresh, 1);
    InterlockedExchange(&loopReported, 1);
}

static void render_playlist(float *dst, int outputs, int frames)
{
    int custom = playlistMode && songLoopSet;

    for (int i = 0; i < frames; i++) {
        int silent = 0;
        if (custom) silent = loopPlayStart + playlistElapsed < 0.0;
        double low = 999000.0 / (double)g.rate;
        double pass = loop_length();
        double high = pass * 500.0;
        if (high > 4999.0) high = 4999.0;
        if (high < low) high = low;
        if (loopFadeOn)
            for (int s = 0; s < stemCount; s++) {
                if (loopFadeGen[s] == loopFadeGeneration) continue;
                for (int j = 0; j < VST_MAX_OUTPUTS; j++) {
                    crossfade_init(&loopFades[s][j], (double)g.rate, low, high);
                    loopFades[s][j].direction = 1.0;
                    loopFades[s][j].last_control = 1.0;
                }
                loopFadeGen[s] = loopFadeGeneration;
            }
        int busyAny = 0;
        double tailTime = loopFadeFrom + playlistElapsed;
        for (int j = 0; j < outputs; j++) {
            float value = 0.0f;
            if (loopFadeOn && j < VST_MAX_OUTPUTS) {
                for (int s = 0; s < stemCount; s++) {
                    double incoming = silent ? 0.0 : (double)track_sample(&stems[s], j);
                    double tail = (double)track_sample_at_time(&stems[s], j, tailTime);
                    double mix1, mix2, sum;
                    int busy;
                    crossfade_update_params(&loopFades[s][j], (double)g.rate, low, high);
                    crossfade_process(&loopFades[s][j], 1.0, tail, incoming, &mix1, &mix2, &sum, &busy);
                    value += (float)sum;
                    busyAny |= busy;
                }
            } else if (!silent) {
                for (int s = 0; s < stemCount; s++) value += track_sample(&stems[s], j);
            }
            dst[(size_t)j * frames + i] = value;
        }
        if (loopFadeOn && !busyAny) loopFadeOn = 0;
        advance_tracks(audioFrames + (ULONGLONG)i + 1);
    }
}

/* How far into the loop the stems have played, in seconds. */
static double playlist_length(void)
{
    double length = 0.0;

    for (int i = 0; i < stemCount; i++) {
        if (!stems[i].rate) continue;
        double seconds = (double)stems[i].frames / (double)stems[i].rate;
        if (seconds > length) length = seconds;
    }
    return length;
}

static int playlist_stems(void)
{
    int playing = 0;
    for (int i = 0; i < stemCount; i++) if (stems[i].frames) playing++;
    return playing;
}

/* A stem the playlist has stopped playing keeps its samples until the next refresh, so
   a block that is already reading them is never asked to wait. */
static float *retiredSamples[QUEUE_FILES];
static int retiredCount, freeSlots[QUEUE_FILES], freeSlotCount;

static void free_retired(void)
{
    for (int i = 0; i < retiredCount; i++) free(retiredSamples[i]);
    retiredCount = 0;
}

/* Clearing frames stops every block on the spot; the samples go a loop later, and the
   slot is filled again only once they are gone. */
static void clear_stem(int slot)
{
    stems[slot].frames = 0;
    InterlockedExchange(&stems[slot].muted, 0);
    MemoryBarrier();

    if (!stems[slot].samples) return;
    if (retiredCount < QUEUE_FILES) retiredSamples[retiredCount++] = stems[slot].samples;
    else free(stems[slot].samples);
}

/* The audio thread reads the pool without a lock, so a stem is published by ordering
   its stores: everything a block reads goes down before frames, which is what makes the
   stem play. A rewritten stem takes a free slot rather than the one it had, because a
   block may be reading that one right now. */
static int publish_stem(const Track *track)
{
    int slot;
    if (freeSlotCount) slot = freeSlots[--freeSlotCount];
    else if (stemCount < QUEUE_FILES) slot = stemCount++;
    else return -1;

    stems[slot].samples = track->samples;
    stems[slot].channels = track->channels;
    stems[slot].rate = track->rate;
    stems[slot].position = track->position;
    stems[slot].fraction = 0.0;
    InterlockedExchange(&stems[slot].muted, 0);
    MemoryBarrier();
    stems[slot].frames = track->frames;
    MemoryBarrier();
    return slot;
}

/* Files dropped into the folder while it plays join the stems at the next loop
   point, where they start from the top of the song with the others, and a stem
   whose file has gone stops playing. */
static void refresh_playlist(void)
{
    if (!playlistFolder) return;

    free_retired();
    freeSlotCount = 0;
    for (int i = 0; i < stemCount; i++) {
        if (stemFiles[i] || stems[i].frames) continue;
        stems[i].samples = NULL;
        if (freeSlotCount < QUEUE_FILES) freeSlots[freeSlotCount++] = i;
    }

    double position = playlistElapsed;
    if (songLoopSet) {
        if (!loopPlaySet) playlist_latch_loop();
        position = loopPlayStart + playlistElapsed;
        if (position < 0.0) position = 0.0;
    }
    int changed = 0;

    if (position > 0.1) log_trace("refreshing the playlist %.3fs into the loop\n", position);

    size_t length = wcslen(playlistFolder);
    wchar_t *pattern = malloc((length + 3) * sizeof *pattern);
    if (!pattern) return;
    swprintf(pattern, length + 3, L"%ls\\*", playlistFolder);

    for (int i = 0; i < stemCount; i++) {
        if (!stemFiles[i] || !stems[i].frames) continue;
        ULONGLONG written = written_time(stemFiles[i]);
        if (written && written == stemWritten[i]) continue;

        /* A file rewritten while the stems were aligned plays from a fresh copy without
           a word; only one that has gone stops playing. One that is there but not
           readable yet is still being written, so it keeps playing what it had and the
           next refresh tries it again. */
        if (written) {
            Track fresh;
            if (decode_track(&fresh, stemFiles[i]) != 0) continue;

            int slot = publish_stem(&fresh);
            if (slot < 0) {
                free(fresh.samples);
                continue;
            }
            log_trace("re-read %ls at %.3fs\n", stemFiles[i], playlistElapsed);
            stemFiles[slot] = stemFiles[i];
            stemWritten[slot] = written;
            stemFiles[i] = NULL;
            clear_stem(i);
            changed = 1;
            continue;
        }

        const wchar_t *base = wcsrchr(stemFiles[i], L'\\');
        char name[128], line[192];
        WideCharToMultiByte(CP_ACP, 0, base ? base + 1 : stemFiles[i], -1, name, sizeof name, NULL, NULL);
        clear_stem(i);
        snprintf(line, sizeof line, "  dropped %s, %d stems playing", name, playlist_stems());
        console_line(line);
        log_trace("dropped %ls at %.3fs, written %llu of %llu\n", stemFiles[i], playlistElapsed,
                  (unsigned long long)written, (unsigned long long)stemWritten[i]);
        stemFiles[i] = NULL;
        changed = 1;
    }

    /* Listed after the checks, so a take written while they ran is in this listing. */
    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find == INVALID_HANDLE_VALUE) return;

    do {
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!is_audio_name(entry.cFileName)) continue;

        size_t nameLength = wcslen(entry.cFileName);
        size_t fileLength = length + nameLength + 2;
        wchar_t *file = malloc(fileLength * sizeof *file);
        if (!file) continue;
        swprintf(file, fileLength, L"%ls\\%ls", playlistFolder, entry.cFileName);

        int known = 0;
        for (int i = 0; i < stemCount && !known; i++)
            known = stemFiles[i] && !_wcsicmp(stemFiles[i], file);
        if (known) {
            free(file);
            continue;
        }

        Track fresh;
        if (decode_track(&fresh, file) != 0) {
            free(file);
            continue;
        }

        fresh.position = position > 0.0 ? (drwav_uint64)(position * (double)fresh.rate) : 0;
        int slot = publish_stem(&fresh);
        if (slot < 0) {
            free(fresh.samples);
            free(file);
            continue;
        }
        stemFiles[slot] = file;
        stemWritten[slot] = written_time(file);
        changed = 1;

        char name[128], line[192];
        WideCharToMultiByte(CP_ACP, 0, entry.cFileName, -1, name, sizeof name, NULL, NULL);
        snprintf(line, sizeof line, "  joined %s, %d stems playing", name, playlist_stems());
        console_line(line);
        log_trace("joined %ls at %.3fs, %.3fs long\n", file, position,
                  fresh.rate ? (double)fresh.frames / (double)fresh.rate : 0.0);
    } while (FindNextFileW(find, &entry));
    FindClose(find);

    if (!changed) return;

    if (cue && cue->pid == GetCurrentProcessId()) {
        cue->stems_count = playlist_stems();
        cue->length = loop_length();
        InterlockedIncrement(&cue->generation);
    }
    if (ratingThread) rating_request(GROUP_RECITATION, L"");
}

static void mute_stems(void)
{
    for (int i = 0; i < stemCount; i++)
        InterlockedExchange(&stems[i].muted, stemFiles[i] ? stem_muted(stemFiles[i]) : 0);
}

static void shuffle(int *items, int count)
{
    for (int i = count - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        int swap = items[i];
        items[i] = items[j];
        items[j] = swap;
    }
}

typedef void (*PathVisitor)(const wchar_t *path);

static void scan_tree(const wchar_t *folder, const wchar_t *extension, PathVisitor visit)
{
    size_t folderLength = wcslen(folder);
    wchar_t *pattern = malloc((folderLength + 3) * sizeof(wchar_t));
    if (!pattern) return;
    swprintf(pattern, folderLength + 3, L"%ls\\*", folder);

    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find == INVALID_HANDLE_VALUE) return;

    do {
        size_t nameLength = wcslen(entry.cFileName);
        wchar_t *path = malloc((folderLength + nameLength + 2) * sizeof(wchar_t));
        if (!path) continue;
        swprintf(path, folderLength + nameLength + 2, L"%ls\\%ls", folder, entry.cFileName);

        int directory = entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        const wchar_t *dot = wcsrchr(entry.cFileName, L'.');
        if (directory && !(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            scan_tree(path, extension, visit);
        else if (!directory && dot && !_wcsicmp(dot, extension)) {
            visit(path);
            continue;
        }
        free(path);
    } while (FindNextFileW(find, &entry));
    FindClose(find);
}

static void scan_audio_tree(const wchar_t *folder, PathVisitor visit)
{
    for (size_t i = 0; i < sizeof audioExtensions / sizeof *audioExtensions; i++)
        scan_tree(folder, audioExtensions[i], visit);
}

static double random_unit(void)
{
    return ((double)rand() * (RAND_MAX + 1.0) + rand()) / ((RAND_MAX + 1.0) * (RAND_MAX + 1.0));
}

static int weighted_pick(const int *taste, int count)
{
    long long total = 0;
    for (int i = 0; i < count; i++) total += taste[i];

    long long ticket = (long long)(random_unit() * (double)total);
    for (int i = 0; i < count; i++)
        if ((ticket -= taste[i]) < 0) return i;
    return count - 1;
}

typedef struct {
    Track track;
    char *name;
} Drum;

static Drum *drums;
static int *drumTaste;
static unsigned char *drumTasted;
static int drumCount, drumCapacity;
static int drumNoteDrum[128], drumVoiceDrum[128];
static Track drumVoices[128];
static float drumNotePeak[128], *drumPeaks;
static size_t drumRootLength;

static int saved_taste(const char *name);

static void add_sample(const wchar_t *path)
{
    if (drumCount == drumCapacity) {
        int capacity = drumCapacity ? drumCapacity * 2 : 64;
        Drum *grown = realloc(drums, (size_t)capacity * sizeof *grown);
        if (!grown) {
            free((void *)path);
            return;
        }
        drums = grown;
        int *tastes = realloc(drumTaste, (size_t)capacity * sizeof *tastes);
        if (!tastes) {
            free((void *)path);
            return;
        }
        drumTaste = tastes;
        drumCapacity = capacity;
    }

    Drum *drum = &drums[drumCount];
    if (decode_track(&drum->track, path) == 0) {
        const wchar_t *relative = path + drumRootLength;
        if (*relative == L'\\') relative++;
        int length = WideCharToMultiByte(CP_ACP, 0, relative, -1, NULL, 0, NULL, NULL);
        drum->name = length > 0 ? malloc((size_t)length) : NULL;
        if (!drum->name) {
            free(drum->track.samples);
            free((void *)path);
            return;
        }
        WideCharToMultiByte(CP_ACP, 0, relative, -1, drum->name, length, NULL, NULL);
        drumTaste[drumCount] = saved_taste(drum->name);
        drumCount++;
    }
    free((void *)path);
}

static int drumSeed;
static uint64_t drumState;

static void seed_drums(int seed)
{
    if (!seed) seed = (int)(((unsigned)rand() << 16 ^ (unsigned)rand()) & 0x7fffffffu);
    drumSeed = seed ? seed : 1;
    drumState = (uint64_t)(unsigned)drumSeed;
}

/* A drum set is drawn from its own seed, so the seed in song.json draws the same set again. */
static int drum_pick(const int *taste, int count)
{
    long long total = 0;
    for (int i = 0; i < count; i++) total += taste[i];

    drumState += 0x9e3779b97f4a7c15ull;
    uint64_t bits = drumState;
    bits = (bits ^ (bits >> 30)) * 0xbf58476d1ce4e5b9ull;
    bits = (bits ^ (bits >> 27)) * 0x94d049bb133111ebull;
    bits ^= bits >> 31;

    long long ticket = (long long)((double)(bits >> 11) * (1.0 / 9007199254740992.0) * (double)total);
    for (int i = 0; i < count; i++)
        if ((ticket -= taste[i]) < 0) return i;
    return count - 1;
}

static void assign_drums(void)
{
    for (int note = 0; note < 128; note++) drumNoteDrum[note] = drum_pick(drumTaste, drumCount);
    memset(drumVoices, 0, sizeof drumVoices);
}

static void load_drums(const char *folder)
{
    wchar_t *wide = widen(folder);
    wchar_t *path = wide ? long_path(wide) : NULL;
    free(wide);
    if (!path || !is_folder_w(path)) {
        log_error("samples_path '%s' is not a folder; drum samples are off.\n", folder);
        free(path);
        return;
    }

    drumRootLength = wcslen(path);
    scan_audio_tree(path, add_sample);
    free(path);
    if (!drumCount) {
        log_error("No audio files under samples_path '%s'.\n", folder);
        return;
    }

    drumPeaks = calloc((size_t)drumCount, sizeof *drumPeaks);
    drumTasted = calloc((size_t)drumCount, 1);
    seed_drums(0);
    assign_drums();
}

static void trigger_drum(int note)
{
    if (!drumCount) return;
    drumVoiceDrum[note] = drumNoteDrum[note];
    drumVoices[note] = drums[drumVoiceDrum[note]].track;
    drumVoices[note].position = 0;
    drumVoices[note].fraction = 0;
}

static void render_drums(float *dst, int outputs, int frames)
{
    memset(drumNotePeak, 0, sizeof drumNotePeak);

    for (int i = 0; i < frames; i++) {
        for (int note = 0; note < 128; note++) {
            Track *voice = &drumVoices[note];
            if (!voice->samples || voice->position >= voice->frames) continue;

            float peak = drumNotePeak[note];
            for (int j = 0; j < outputs; j++) {
                float value = track_sample(voice, j);
                dst[(size_t)j * frames + i] += value;
                float magnitude = fabsf(value);
                if (magnitude > peak) peak = magnitude;
            }
            drumNotePeak[note] = peak;

            voice->fraction += (double)voice->rate / g.rate;
            drwav_uint64 whole = (drwav_uint64)voice->fraction;
            voice->fraction -= (double)whole;
            voice->position += whole;
        }
    }

    if (!drumPeaks || !drumTasted) return;

    int touched[128], count = 0;
    for (int note = 0; note < 128; note++) {
        int drum = drumVoiceDrum[note];
        float peak = drumNotePeak[note];
        if (peak == 0.0f || peak < drumPeaks[drum]) continue;
        if (drumPeaks[drum] == 0.0f) touched[count++] = drum;
        drumPeaks[drum] = peak;
    }

    for (int i = 0; i < count; i++) {
        if (drumPeaks[touched[i]] > TASTE_GATE) drumTasted[touched[i]] = 1;
        drumPeaks[touched[i]] = 0.0f;
    }
}

static HMODULE vstLibraries[VST_MAX_PLUGINS];
static char vstNames[VST_MAX_PLUGINS][VST_NAME];
static int vstLibraryCount, vstActiveLibrary = -1, vstOutputCount, vstProgram, vstPresetCount;
static AEffect *vstInstances[VST_MAX_PLUGINS];
static int vstLibraryPresets[VST_MAX_PLUGINS], vstLibraryLow[VST_MAX_PLUGINS], vstLibraryHigh[VST_MAX_PLUGINS];
static int *vstTastes[VST_MAX_PLUGINS];
static int vstTasted, vstTasteLibrary = -1, vstTasteProgram;

static void init_vst_taste(int library);
static int find_vst_library(const char *name);

static void taste_flush(void)
{
    if (vstTasted) {
        vstTasted = 0;
        if (vstTasteLibrary >= 0 && vstTastes[vstTasteLibrary] &&
            vstTasteProgram < vstLibraryPresets[vstTasteLibrary])
            vstTastes[vstTasteLibrary][vstTasteProgram]++;
    }

    if (!drumTasted) return;
    for (int i = 0; i < drumCount; i++) {
        if (!drumTasted[i]) continue;
        drumTasted[i] = 0;
        drumTaste[i]++;
    }
}

static void taste_tick(int frames)
{
    static long long tasteFrames;

    tasteFrames += frames;
    if (tasteFrames < (long long)g.rate) return;
    tasteFrames -= (long long)g.rate;
    taste_flush();
}

static VstStats *find_vst_stats(const char *name, const char *file)
{
    size_t length = strlen(file);
    if (length > 4 && !_stricmp(file + length - 4, ".dll")) length -= 4;

    for (int i = 0; i < vstStatsCount; i++) {
        if (!_stricmp(vstStats[i].name, name)) return &vstStats[i];
        if (strlen(vstStats[i].name) == length && !_strnicmp(vstStats[i].name, file, length))
            return &vstStats[i];
    }
    return NULL;
}

static float *vstZeros, *vstOutputMemory;
static float **vstInputs, **vstOutputs;

static double vst_log_time(void);

static const char *host_opcode_name(int32_t opcode)
{
    switch (opcode) {
    case audioMasterVersion: return "version";
    case audioMasterGetSampleRate: return "getSampleRate";
    case audioMasterGetBlockSize: return "getBlockSize";
    case audioMasterGetCurrentProcessLevel: return "getCurrentProcessLevel";
    case audioMasterGetVendorString: return "getVendorString";
    case audioMasterGetProductString: return "getProductString";
    case audioMasterGetVendorVersion: return "getVendorVersion";
    default: return NULL;
    }
}

/* The first call of each opcode is logged with what the host answered. A plugin that
   prints a complaint to the console is usually asking the host for something here, so
   an unhandled opcode in the log names the reason. */
static intptr_t host_callback(AEffect *effect, int32_t opcode, int32_t index, intptr_t value,
                              void *ptr, float opt)
{
    (void)index;
    (void)value;
    (void)opt;

    intptr_t result;
    switch (opcode) {
    case audioMasterVersion: result = 2400; break;
    case audioMasterGetSampleRate: result = (intptr_t)g.rate; break;
    case audioMasterGetBlockSize: result = g.bufferSize; break;
    case audioMasterGetCurrentProcessLevel: result = 2; break;
    case audioMasterGetVendorVersion: result = 1; break;
    case audioMasterGetVendorString:
    case audioMasterGetProductString:
        if (ptr) strcpy((char *)ptr, "restless_virtuoso");
        result = 1;
        break;
    default: result = 0;
    }

    static unsigned char logged[256], loggedOther;
    int known = opcode >= 0 && opcode < 256;
    int first = known ? !logged[opcode] : !loggedOther;
    if (known) logged[opcode] = 1;
    else loggedOther = 1;
    if (first) {
        const char *name = host_opcode_name(opcode);
        log_trace("[%9.3f] thread %lu host callback for %p, opcode %d %s%s -> %lld\n",
                  vst_log_time(), GetCurrentThreadId(), (void *)effect, opcode,
                  name ? name : "unhandled", name ? "" : " (answered 0)", (long long)result);
    }
    return result;
}

static AEffect *create_effect(HMODULE library)
{
    char module[MAX_PATH] = "";
    GetModuleFileNameA(library, module, MAX_PATH);

    AEffect *(*entry)(VstHostCallbackProc) = (void *)GetProcAddress(library, "VSTPluginMain");
    if (!entry) entry = (void *)GetProcAddress(library, "main");
    if (!entry) return NULL;

    log_trace("[%9.3f] thread %lu creating plugin from '%s'\n", vst_log_time(), GetCurrentThreadId(), module);
    AEffect *effect = entry(host_callback);
    log_trace("[%9.3f] thread %lu plugin from '%s' %s\n", vst_log_time(), GetCurrentThreadId(), module,
              effect && effect->magic == kVstEffectMagic ? "created" : "refused to start");
    if (!effect || effect->magic != kVstEffectMagic) return NULL;
    return effect;
}

/* Milliseconds since the first plugin call of the run, so each entry in the log can
   be lined up with what the plugin itself prints to the console. */
static double vst_log_time(void)
{
    static LARGE_INTEGER start, frequency;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!start.QuadPart) {
        QueryPerformanceFrequency(&frequency);
        start = now;
    }
    return (double)(now.QuadPart - start.QuadPart) * 1000.0 / (double)frequency.QuadPart;
}

static const char *vst_opcode_name(int opcode)
{
    switch (opcode) {
    case effOpen: return "open";
    case effClose: return "close";
    case effSetProgram: return "setProgram";
    case effSetSampleRate: return "setSampleRate";
    case effSetBlockSize: return "setBlockSize";
    case effMainsChanged: return "mainsChanged";
    case effEditGetRect: return "editGetRect";
    case effEditOpen: return "editOpen";
    case effEditClose: return "editClose";
    case effProcessEvents: return "processEvents";
    case effGetEffectName: return "getEffectName";
    default: return "opcode";
    }
}

/* Every plugin call made while a sound changes is logged either side of the call, so
   the pair brackets anything the plugin prints while it runs. */
static VstIntPtr vst_call(AEffect *effect, int opcode, int index, VstIntPtr value, void *ptr, float opt)
{
    unsigned long thread = GetCurrentThreadId();
    log_trace("[%9.3f] thread %lu %p > %s %d %lld %g\n", vst_log_time(), thread, (void *)effect,
              vst_opcode_name(opcode), index, (long long)value, opt);
    VstIntPtr result = effect->dispatcher(effect, opcode, index, value, ptr, opt);
    log_trace("[%9.3f] thread %lu %p < %s = %lld\n", vst_log_time(), thread, (void *)effect,
              vst_opcode_name(opcode), (long long)result);
    return result;
}

static void vst_free_buffers(void)
{
    free(vstZeros);
    free(vstInputs);
    free(vstOutputMemory);
    free(vstOutputs);
    vstZeros = NULL;
    vstInputs = NULL;
    vstOutputMemory = NULL;
    vstOutputs = NULL;
}

static int vst_allocate(int frames)
{
    int slots = vstEffect->numInputs > 2 ? vstEffect->numInputs : 2;

    vstZeros = calloc((size_t)frames, sizeof(float));
    vstInputs = malloc((size_t)slots * sizeof *vstInputs);
    vstOutputs = malloc((size_t)vstOutputCount * sizeof *vstOutputs);
    vstOutputMemory = malloc((size_t)vstOutputCount * frames * sizeof *vstOutputMemory);
    if (!vstZeros || !vstInputs || !vstOutputs || !vstOutputMemory) {
        vst_free_buffers();
        return -1;
    }

    for (int i = 0; i < slots; i++) vstInputs[i] = vstZeros;
    for (int j = 0; j < vstOutputCount; j++) vstOutputs[j] = vstOutputMemory + (size_t)j * frames;
    return 0;
}

static int vst_start(void)
{
    if (!vstEffect) return 0;

    log_trace("[%9.3f] starting plugin %p at %.0f Hz, %d frames, %d outputs\n", vst_log_time(),
              (void *)vstEffect, g.rate, (int)g.bufferSize, vstOutputCount);
    vst_call(vstEffect, effSetSampleRate, 0, 0, NULL, (float)g.rate);
    vst_call(vstEffect, effSetBlockSize, 0, g.bufferSize, NULL, 0);
    vst_call(vstEffect, effMainsChanged, 0, 1, NULL, 0);
    if (vst_allocate((int)g.bufferSize) != 0) {
        log_error("Out of memory for the VST buffers.\n");
        return -1;
    }
    return 0;
}

static void vst_stop(void)
{
    if (!vstEffect) return;
    log_trace("[%9.3f] stopping plugin %p\n", vst_log_time(), (void *)vstEffect);
    vst_call(vstEffect, effMainsChanged, 0, 0, NULL, 0);
    vst_free_buffers();
}

/* Some plugins ignore effSetProgram, so the chosen preset also arrives as raw MIDI:
   bank select MSB and LSB for presets past 127, then the program change. */
static void send_vst_program_change(int program)
{
    VstMidiEvent midi[3];
    struct {
        VstInt32 numEvents;
        VstIntPtr reserved;
        VstEvent *events[3];
    } events;
    int bank = program / 128;

    memset(midi, 0, sizeof midi);
    for (int i = 0; i < 3; i++) {
        midi[i].type = kVstMidiType;
        midi[i].byteSize = sizeof midi[i];
    }
    midi[0].midiData[0] = (char)0xB0;
    midi[0].midiData[2] = (char)(bank >> 7);
    midi[1].midiData[0] = (char)0xB0;
    midi[1].midiData[1] = 32;
    midi[1].midiData[2] = (char)(bank & 0x7f);
    midi[2].midiData[0] = (char)0xC0;
    midi[2].midiData[1] = (char)(program % 128);

    memset(&events, 0, sizeof events);
    events.numEvents = 3;
    for (int i = 0; i < 3; i++) events.events[i] = (VstEvent *)&midi[i];
    log_trace("[%9.3f] program change to %d (bank %d)\n", vst_log_time(), program, bank);
    vst_call(vstEffect, effProcessEvents, 0, 0, &events, 0);
}

/* One instance per plugin is kept for the life of the program: a sound change
   activates an instance that is already open instead of destroying it and building
   it again, which some plugins report on the console and all of them pay for in load
   time. Only the active instance is processed. */
static int start_vst(int library, int program, int octave)
{
    int fresh = vstInstances[library] == NULL;
    AEffect *effect = fresh ? create_effect(vstLibraries[library]) : vstInstances[library];
    log_trace("[%9.3f] start_vst '%s' library %d, %s instance %p, requested preset %d, octave %+d\n",
              vst_log_time(), vstNames[library], library, fresh ? "new" : "existing", (void *)effect,
              program + 1, octave);
    if (!effect) return -1;

    if (fresh) {
        if (!effect->dispatcher || (!(effect->flags & effFlagsIsSynth) && effect->numInputs > 0) ||
            effect->numOutputs < 1 || effect->numOutputs > VST_MAX_OUTPUTS ||
            (!effect->processReplacing && !effect->process)) {
            vst_call(effect, effClose, 0, 0, NULL, 0);
            return -1;
        }

        vst_call(effect, effOpen, 0, 0, NULL, 0);
        vstInstances[library] = effect;
    }

    vstEffect = effect;
    vstActiveLibrary = library;
    vstOutputCount = effect->numOutputs;

    vstPresetCount = vstLibraryPresets[library];
    vstRangeLow = vstLibraryLow[library];
    vstRangeHigh = vstLibraryHigh[library];
    vstProgram = 0;
    vstOctave = octave;
    if (vstPresetCount > 0) {
        if (program >= 0 && program < vstPresetCount) vstProgram = program;
        else vstProgram = weighted_pick(vstTastes[library], vstPresetCount);
    }
    log_trace("[%9.3f] plugin %p: %d presets, program %d, octave %+d, ASIO %s\n", vst_log_time(),
              (void *)effect, vstPresetCount, vstProgram, vstOctave, g.started ? "running" : "stopped");
    if (vstPresetCount > 1)
        vst_call(effect, effSetProgram, 0, vstProgram, NULL, 0);

    if (vst_start() != 0) {
        log_trace("[%9.3f] plugin %p did not start\n", vst_log_time(), (void *)effect);
        vst_stop();
        vstEffect = NULL;
        vstActiveLibrary = -1;
        if (fresh) {
            vst_call(effect, effClose, 0, 0, NULL, 0);
            vstInstances[library] = NULL;
        }
        return -1;
    }
    if (vstPresetCount > 1) send_vst_program_change(vstProgram);
    return 0;
}

static void add_vst(const wchar_t *path)
{
    if (vstLibraryCount == VST_MAX_PLUGINS) {
        free((void *)path);
        return;
    }

    HMODULE library = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!library) log_error("Could not load '%ls'.\n", path);
    else if (GetProcAddress(library, "VSTPluginMain") || GetProcAddress(library, "main")) {
        const wchar_t *base = wcsrchr(path, L'\\');
        wchar_t file[VST_NAME];
        wcsncpy(file, base ? base + 1 : path, VST_NAME - 1);
        file[VST_NAME - 1] = 0;
        WideCharToMultiByte(CP_ACP, 0, file, -1, vstNames[vstLibraryCount], VST_NAME, NULL, NULL);
        vstLibraries[vstLibraryCount] = library;
        init_vst_taste(vstLibraryCount);
        vstLibraryCount++;
    } else FreeLibrary(library);

    free((void *)path);
}

static const char *json_value(const char *text, const char *key)
{
    size_t length = strlen(key);
    for (const char *at = text; (at = strchr(at, '"')); at++) {
        at++;
        if (strncmp(at, key, length) || at[length] != '"') continue;
        at += length + 1;
        while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
        if (*at++ != ':') continue;
        while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
        return at;
    }
    return NULL;
}

static const char *skip_space(const char *at)
{
    while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
    return at;
}

static const char *json_text(const char *at, char *out, size_t size)
{
    if (*at != '"') return NULL;

    size_t length = 0;
    for (at++; *at && *at != '"'; at++) {
        char value = *at;
        if (value == '\\' && at[1]) value = *++at;
        if (length + 1 < size) out[length++] = value;
    }
    if (*at != '"') return NULL;
    out[length] = 0;
    return at + 1;
}

typedef struct {
    char *name;
    int taste;
} TasteEntry;

typedef struct {
    int number, octave, taste;
} PresetEntry;

typedef struct {
    char *name;
    PresetEntry *entries;
    int count;
} PresetTaste;

static TasteEntry *fileDrums;
static int fileDrumCount, fileDrumCapacity;
static PresetTaste *filePresets;
static int filePresetCount, filePresetCapacity;
static const char *settingsPath;
static Options *settingsOptions;

static int saved_taste(const char *name)
{
    for (int i = 0; i < fileDrumCount; i++)
        if (!strcmp(fileDrums[i].name, name)) return fileDrums[i].taste;
    return TASTE_START;
}

static void add_file_drum(const char *name, int taste)
{
    if (fileDrumCount == fileDrumCapacity) {
        int capacity = fileDrumCapacity ? fileDrumCapacity * 2 : 64;
        TasteEntry *grown = realloc(fileDrums, (size_t)capacity * sizeof *grown);
        if (!grown) return;
        fileDrums = grown;
        fileDrumCapacity = capacity;
    }
    char *copy = malloc(strlen(name) + 1);
    if (!copy) return;
    strcpy(copy, name);
    fileDrums[fileDrumCount].name = copy;
    fileDrums[fileDrumCount].taste = taste;
    fileDrumCount++;
}

static void add_file_preset(const char *name, PresetEntry *entries, int count)
{
    if (filePresetCount == filePresetCapacity) {
        int capacity = filePresetCapacity ? filePresetCapacity * 2 : 32;
        PresetTaste *grown = realloc(filePresets, (size_t)capacity * sizeof *grown);
        if (!grown) {
            free(entries);
            return;
        }
        filePresets = grown;
        filePresetCapacity = capacity;
    }
    char *copy = malloc(strlen(name) + 1);
    if (!copy) {
        free(entries);
        return;
    }
    strcpy(copy, name);
    filePresets[filePresetCount].name = copy;
    filePresets[filePresetCount].entries = entries;
    filePresets[filePresetCount].count = count;
    filePresetCount++;
}

static void load_drum_tastes(const char *object)
{
    const char *at = object + 1;
    for (;;) {
        char name[512];
        at = skip_space(at);
        at = json_text(at, name, sizeof name);
        if (!at) return;
        at = skip_space(at);
        if (*at++ != ':') return;
        at = skip_space(at);

        char *end = NULL;
        long taste = strtol(at, &end, 10);
        if (end == at) return;
        add_file_drum(name, (int)taste);

        at = skip_space(end);
        if (*at != ',') return;
        at++;
    }
}

static void load_preset_tastes(const char *object)
{
    const char *at = object + 1;
    for (;;) {
        char name[VST_NAME];
        at = skip_space(at);
        at = json_text(at, name, sizeof name);
        if (!at) return;
        at = skip_space(at);
        if (*at++ != ':') return;
        at = skip_space(at);
        if (*at++ != '{') return;

        PresetEntry *entries = NULL;
        int count = 0, capacity = 0;
        for (;;) {
            char key[24];
            at = skip_space(at);
            if (*at == '}') {
                at++;
                break;
            }

            at = json_text(at, key, sizeof key);
            int number = 0, octave = 0;
            if (!at || sscanf(key, "%d/%d", &number, &octave) != 2) {
                free(entries);
                return;
            }
            at = skip_space(at);
            if (*at++ != ':') {
                free(entries);
                return;
            }
            at = skip_space(at);

            char *end = NULL;
            long taste = strtol(at, &end, 10);
            if (end == at) {
                free(entries);
                return;
            }
            if (count == capacity) {
                int grown = capacity ? capacity * 2 : 16;
                PresetEntry *values = realloc(entries, (size_t)grown * sizeof *values);
                if (!values) {
                    free(entries);
                    return;
                }
                entries = values;
                capacity = grown;
            }
            entries[count].number = number;
            entries[count].octave = octave;
            entries[count++].taste = (int)taste;

            at = skip_space(end);
            if (*at == ',') at++;
            else if (*at != '}') {
                free(entries);
                return;
            }
        }

        if (count) add_file_preset(name, entries, count);
        else free(entries);

        at = skip_space(at);
        if (*at != ',') return;
        at++;
    }
}

static void load_taste(const char *text)
{
    const char *taste = json_value(text, "taste");
    if (!taste || *taste != '{') return;

    const char *samples = json_value(taste, "samples");
    if (samples && *samples == '{') load_drum_tastes(samples);

    const char *synths = json_value(taste, "synths");
    if (synths && *synths == '{') load_preset_tastes(synths);
}

static void init_vst_taste(int library)
{
    VstStats *stats = find_vst_stats("", vstNames[library]);

    if (!stats || stats->presets <= 0) {
        AEffect *effect = create_effect(vstLibraries[library]);
        if (effect && effect->dispatcher) {
            vstLibraryPresets[library] = effect->numPrograms;
            vst_call(effect, effClose, 0, 0, NULL, 0);
        }
    } else vstLibraryPresets[library] = stats->presets;

    vstLibraryLow[library] = stats ? stats->low : 0;
    vstLibraryHigh[library] = stats ? stats->high : 127;

    /* A wrap over a span that is not whole octaves changes the pitch class, so the
       range is taken inward to the nearest one. */
    int span = vstLibraryHigh[library] - vstLibraryLow[library] + 1;
    if (span >= 12) {
        int excess = span % 12;
        vstLibraryLow[library] += excess / 2;
        vstLibraryHigh[library] -= excess - excess / 2;
    }

    int count = vstLibraryPresets[library];
    if (count <= 0) return;

    int *taste = malloc((size_t)count * sizeof *taste);
    if (!taste) {
        vstLibraryPresets[library] = 0;
        return;
    }
    for (int i = 0; i < count; i++) taste[i] = TASTE_START;

    for (int i = 0; i < filePresetCount; i++) {
        if (_stricmp(filePresets[i].name, vstNames[library])) continue;
        for (int j = 0; j < filePresets[i].count; j++) {
            PresetEntry *entry = &filePresets[i].entries[j];
            if (entry->number < 1 || entry->number > count || entry->octave) continue;
            taste[entry->number - 1] = entry->taste;
        }
        break;
    }
    vstTastes[library] = taste;
}

static void json_write_text(FILE *file, const char *text)
{
    fputc('"', file);
    for (; *text; text++) {
        if (*text == '\\' || *text == '"') fputc('\\', file);
        fputc(*text, file);
    }
    fputc('"', file);
}

static int write_drums(FILE *file, int keep)
{
    if (keep) {
        for (int i = 0; i < fileDrumCount; i++) {
            fprintf(file, "%s\n      ", i ? "," : "");
            json_write_text(file, fileDrums[i].name);
            fprintf(file, ": %d", fileDrums[i].taste);
        }
        return fileDrumCount;
    }

    for (int i = 0; i < drumCount; i++) {
        fprintf(file, "%s\n      ", i ? "," : "");
        json_write_text(file, drums[i].name);
        fprintf(file, ": %d", drumTaste[i]);
    }
    return drumCount;
}

static void write_preset_entries(FILE *file, const PresetEntry *entries, int count)
{
    if (!count) {
        fprintf(file, "{}");
        return;
    }

    fprintf(file, "{ ");
    for (int i = 0; i < count; i++)
        fprintf(file, "%s\"%d/%+d\": %d", i ? ", " : "", entries[i].number, entries[i].octave,
                entries[i].taste);
    fprintf(file, " }");
}

static int write_presets(FILE *file, int keep)
{
    if (keep) {
        for (int i = 0; i < filePresetCount; i++) {
            fprintf(file, "%s\n      ", i ? "," : "");
            json_write_text(file, filePresets[i].name);
            fprintf(file, ": ");
            write_preset_entries(file, filePresets[i].entries, filePresets[i].count);
        }
        return filePresetCount;
    }

    int written = 0;
    for (int i = 0; i < vstLibraryCount; i++) {
        int count = vstLibraryPresets[i];
        if (!count || !vstTastes[i]) continue;
        fprintf(file, "%s\n      ", written++ ? "," : "");
        json_write_text(file, vstNames[i]);
        fprintf(file, ": { ");
        for (int j = 0; j < count; j++)
            fprintf(file, "%s\"%d/+0\": %d", j ? ", " : "", j + 1, vstTastes[i][j]);
        fprintf(file, " }");
    }
    return written;
}

static int save_settings(const char *path, const Options *options)
{
    FILE *file = fopen(path, "wb");
    if (!file) {
        log_error("Could not save settings '%s'.\n", path);
        return -1;
    }

    taste_flush();
    fprintf(file, "{\n  \"instrument\": ");
    json_write_text(file, options->instrument);
    fprintf(file, ",\n  \"input-channel\": %d,\n", options->inputChannel);
    if (options->samplesPath[0]) {
        fprintf(file, "  \"samples_path\": ");
        json_write_text(file, options->samplesPath);
        fprintf(file, ",\n");
    }
    if (options->vstsPath[0]) {
        fprintf(file, "  \"vsts_path\": ");
        json_write_text(file, options->vstsPath);
        fprintf(file, ",\n");
    }
    if (options->randomScale) fprintf(file, "  \"random_scale\": 1,\n");
    if (!options->pitchBend) fprintf(file, "  \"pitchbend\": 0,\n");
    fprintf(file, "  \"samples_ratio\": %d,\n  \"taste\": {\n    \"samples\": {", options->samplesRatio);

    int drumsWritten = write_drums(file, options->samplesPath[0] && !drumCount);
    fprintf(file, "%s},\n    \"synths\": {", drumsWritten ? "\n    " : "");
    int presetsWritten = write_presets(file, options->vstsPath[0] && !vstLibraryCount);
    fprintf(file, "%s}\n  }\n}\n", presetsWritten ? "\n    " : "");

    int failed = ferror(file);
    fclose(file);
    if (failed) {
        log_error("Could not write settings '%s'.\n", path);
        return -1;
    }
    return 0;
}

static void load_vst_stats(const wchar_t *folder)
{
    static const wchar_t *names[] = {L"vsti_stats.txt", L"vst_stats.txt"};
    wchar_t file[32768];
    FILE *input = NULL;
    for (int i = 0; i < 2 && !input; i++) {
        swprintf(file, 32768, L"%ls\\%ls", folder, names[i]);
        input = _wfopen(file, L"rb");
    }
    if (!input) return;

    fseek(input, 0, SEEK_END);
    long size = ftell(input);
    fseek(input, 0, SEEK_SET);
    char *text = size > 0 ? malloc((size_t)size + 1) : NULL;
    if (text) text[fread(text, 1, (size_t)size, input)] = 0;
    fclose(input);
    if (!text) return;

    char *at = text;
    while (vstStatsCount < VST_MAX_PLUGINS && (at = strchr(at, '"'))) {
        char *name = ++at;
        char *nameEnd = strchr(name, '"');
        if (!nameEnd) break;
        at = nameEnd + 1;

        char *value = nameEnd + 1;
        while (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n') value++;
        if (*value++ != ':') continue;
        while (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n') value++;
        if (*value != '{') continue;

        char *objectEnd = strchr(value, '}');
        if (!objectEnd) break;
        char brace = *objectEnd;
        *objectEnd = 0;

        VstStats *stats = &vstStats[vstStatsCount++];
        size_t length = (size_t)(nameEnd - name);
        if (length >= VST_NAME) length = VST_NAME - 1;
        memcpy(stats->name, name, length);
        stats->name[length] = 0;
        if (length > 4 && !_stricmp(stats->name + length - 4, ".dll")) stats->name[length - 4] = 0;

        const char *presets = json_value(value, "presets");
        const char *range = json_value(value, "range");
        stats->presets = presets ? atoi(presets) : 0;
        stats->low = 0;
        stats->high = 127;
        if (range && *range == '[') {
            const char *comma = strchr(range, ',');
            stats->low = atoi(range + 1);
            stats->high = comma ? atoi(comma + 1) : stats->low;
            if (stats->low < 0) stats->low = 0;
            if (stats->low > 127) stats->low = 127;
            if (stats->high < 0) stats->high = 0;
            if (stats->high > 127) stats->high = 127;
            if (stats->low > stats->high) {
                int swap = stats->low;
                stats->low = stats->high;
                stats->high = swap;
            }
        }

        *objectEnd = brace;
        at = objectEnd + 1;
    }
    free(text);
}

static void load_vsts(const char *folder)
{
    wchar_t *wide = widen(folder);
    wchar_t *path = wide ? long_path(wide) : NULL;
    free(wide);
    if (!path || !is_folder_w(path)) {
        log_error("vsts_path '%s' is not a folder; no VST is used.\n", folder);
        free(path);
        return;
    }

    load_vst_stats(path);
    scan_tree(path, L".dll", add_vst);
    free(path);
    if (!vstLibraryCount)
        log_error("No VST plugins under vsts_path '%s'.\n", folder);
}

static void render_vst(float *dst, int outputs, int frames)
{
    if (!vstEffect) return;
    if (vstChanging) vstProcessedWhileChanging = 1;

    /* Processing is logged when it starts and whenever it comes back after a gap, so a
       message the plugin prints on the console can be placed beside the audio state it
       saw at that moment. */
    static AEffect *processed;
    static double lastProcess;
    double now = vst_log_time();
    if (vstEffect != processed) {
        log_trace("[%9.3f] thread %lu processing starts: plugin %p, inputs %d outputs %d, flags 0x%x, "
                  "%s, sound %d, %d frames at %.0f Hz\n", now, GetCurrentThreadId(), (void *)vstEffect,
                  vstEffect->numInputs, vstEffect->numOutputs, (unsigned)vstEffect->flags,
                  vstEffect->processReplacing ? "processReplacing" : "process", g.soundNumber,
                  frames, g.rate);
        processed = vstEffect;
    } else if (lastProcess && now - lastProcess > 100.0) {
        log_trace("[%9.3f] thread %lu processing resumes after %.0f ms on plugin %p, sound %d\n",
                  now, GetCurrentThreadId(), now - lastProcess, (void *)vstEffect, g.soundNumber);
    }
    lastProcess = now;

    if (midiEvents.numEvents)
        vstEffect->dispatcher(vstEffect, effProcessEvents, 0, 0, (VstEvents *)&midiEvents, 0);

    if (vstEffect->processReplacing) {
        vstEffect->processReplacing(vstEffect, vstInputs, vstOutputs, frames);
    } else {
        memset(vstOutputMemory, 0, (size_t)vstOutputCount * frames * sizeof *vstOutputMemory);
        vstEffect->process(vstEffect, vstInputs, vstOutputs, frames);
    }

    float peak = 0.0f;
    for (int j = 0; j < outputs; j++) {
        const float *source = vstOutputs[j % vstOutputCount];
        for (int i = 0; i < frames; i++) {
            float value = source[i];
            dst[(size_t)j * frames + i] += value;
            float magnitude = fabsf(value);
            if (magnitude > peak) peak = magnitude;
        }
    }

    if (!vstTasted && peak > TASTE_GATE && vstActiveLibrary >= 0 && vstTastes[vstActiveLibrary] &&
        vstProgram < vstLibraryPresets[vstActiveLibrary]) {
        vstTasted = 1;
        vstTasteLibrary = vstActiveLibrary;
        vstTasteProgram = vstProgram;
    }
}

static void choose_sound(int samplesRatio)
{
    g.samplesSound = drumCount && (!vstLibraryCount || rand() % 100 < samplesRatio);
}

static void render_instruments(float *dst, int outputs, int frames)
{
    memset(dst, 0, (size_t)outputs * frames * sizeof *dst);
    if (g.samplesSound) render_drums(dst, outputs, frames);
    else render_vst(dst, outputs, frames);
}

static AEffect *vstEditor;
static HWND vstEditorWindow;
static ULONGLONG vstEditorIdle;
static int vstEditorRequested;

/* The editor window is the plugin's parent, and its close button only hides it, so a
   plugin keeps the window it made until the sound moves to another plugin. */
static LRESULT CALLBACK editor_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_CLOSE) {
        ShowWindow(window, SW_HIDE);
        return 0;
    }
    return DefWindowProcA(window, message, wparam, lparam);
}

static void close_vst_editor(void)
{
    if (!vstEditor) return;
    vst_call(vstEditor, effEditClose, 0, 0, NULL, 0);
    vstEditor = NULL;
    DestroyWindow(vstEditorWindow);
    vstEditorWindow = NULL;
}

static void open_vst_editor(void)
{
    if (!(vstEffect->flags & effFlagsHasEditor)) return;

    ERect *rect = NULL;
    vstEffect->dispatcher(vstEffect, effEditGetRect, 0, 0, &rect, 0);
    int width = rect && rect->right > rect->left ? rect->right - rect->left : 640;
    int height = rect && rect->bottom > rect->top ? rect->bottom - rect->top : 480;

    WNDCLASSA windowClass;
    memset(&windowClass, 0, sizeof windowClass);
    windowClass.lpfnWndProc = editor_proc;
    windowClass.hInstance = GetModuleHandleA(NULL);
    windowClass.lpszClassName = "RestlessVirtuosoEditorWindow";
    RegisterClassA(&windowClass);

    DWORD style = (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX)) | WS_CLIPCHILDREN;
    RECT area = {0, 0, width, height};
    AdjustWindowRect(&area, style, FALSE);
    vstEditorWindow = CreateWindowExA(WS_EX_TOOLWINDOW, windowClass.lpszClassName, vstNames[vstActiveLibrary],
                                      style, CW_USEDEFAULT, CW_USEDEFAULT, area.right - area.left,
                                      area.bottom - area.top, NULL, NULL, windowClass.hInstance, NULL);
    if (!vstEditorWindow) return;

    vst_call(vstEffect, effEditOpen, 0, 0, vstEditorWindow, 0);
    vstEditor = vstEffect;
    ShowWindow(vstEditorWindow, SW_SHOW);
}

/* Ctrl+G opens the editor of the plugin that is playing, or brings back the one its
   close button hid; another plugin's sound, or the drums, closes the window. */
static void sync_vst_editor(void)
{
    AEffect *playing = g.samplesSound ? NULL : vstEffect;
    if (vstEditor && vstEditor != playing) close_vst_editor();
    if (playing && vstEditorRequested) {
        if (vstEditor) ShowWindow(vstEditorWindow, SW_RESTORE);
        else open_vst_editor();
    }
    vstEditorRequested = 0;
}

/* Plugins draw their editors from effEditIdle, on the thread that made them: this
   program's main loop. */
static void idle_vst_editor(void)
{
    if (!vstEditor) return;
    ULONGLONG now = GetTickCount64();
    if (now - vstEditorIdle < 15) return;
    vstEditorIdle = now;
    vstEditor->dispatcher(vstEditor, effEditIdle, 0, 0, NULL, 0);
}

static void suspend_vst_effect(void)
{
    if (vstEffect) log_trace("[%9.3f] suspending plugin %p\n", vst_log_time(), (void *)vstEffect);
    taste_flush();
    vst_stop();
    vstEffect = NULL;
    vstActiveLibrary = -1;
}

static void close_vst_effect(void)
{
    close_vst_editor();
    suspend_vst_effect();
    for (int i = 0; i < VST_MAX_PLUGINS; i++) {
        if (!vstInstances[i]) continue;
        vst_call(vstInstances[i], effClose, 0, 0, NULL, 0);
        vstInstances[i] = NULL;
    }
}

/* One list for every running instance, so a number names the same sound in each take.
   Every drawn sound takes a new number, so a draw never jumps back to an older sound. */
#define SOUND_MAX 1024
#define SOUND_NAME 128
#define INSTRUMENT_MAX 64
#define AUDIO_MAX 16

typedef struct {
    volatile LONG lock;
    volatile LONG count;
    char name[SOUND_MAX][SOUND_NAME];
    int seed[SOUND_MAX];
    volatile LONG instrumentCount;
    char instrument[INSTRUMENT_MAX][MAX_PATH];
    int last[INSTRUMENT_MAX];
    volatile LONG pid[INSTRUMENT_MAX];
    volatile LONGLONG beat[INSTRUMENT_MAX];
    volatile LONG audioCount;
    char audio[AUDIO_MAX][MAX_PATH];
    volatile LONG audioChannel[AUDIO_MAX];
    volatile LONG audioPid[AUDIO_MAX];
    volatile LONGLONG audioBeat[AUDIO_MAX];
} SoundList;

static HANDLE soundMapping;
static SoundList *soundList;

static void open_sounds(void)
{
    if (soundMapping) return;
    soundMapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(SoundList),
                                      "Local\\RestlessVirtuosoSounds");
    soundList = soundMapping ? MapViewOfFile(soundMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SoundList)) : NULL;
}

static int sound_list_vst_combo(const char *name, int library, int program)
{
    if (strncmp(name, "VST ", 4)) return 0;

    const char *field = strstr(name, ", preset ");
    if (program < 0) {
        if (field) return 0;
    } else if (!field || (int)strtol(field + 9, NULL, 10) != program + 1) return 0;

    const char *comma = strstr(name + 4, ", ");
    if (!comma || (size_t)(comma - name - 4) >= VST_NAME) return 0;
    char plugin[VST_NAME];
    size_t length = (size_t)(comma - name - 4);
    memcpy(plugin, name + 4, length);
    plugin[length] = 0;
    return find_vst_library(plugin) == library;
}

static int vst_combo_in(const SoundList *list, int library, int program)
{
    if (!list) return 0;
    for (int i = 0; i < (int)list->count; i++)
        if (sound_list_vst_combo(list->name[i], library, program)) return 1;
    return 0;
}

static int vst_combo_in_song(int library, int program)
{
    open_sounds();
    if (!soundList) return 0;

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);
    int used = vst_combo_in(soundList, library, program);
    InterlockedExchange(&soundList->lock, 0);
    return used;
}

static int sound_append(SoundList *list, const char *name, int seed)
{
    int count = (int)list->count;
    if (count >= SOUND_MAX) return 0;

    strncpy(list->name[count], name, SOUND_NAME - 1);
    list->name[count][SOUND_NAME - 1] = 0;
    list->seed[count] = seed;
    list->count = count + 1;
    return count + 1;
}

/* Adds a drawn VST sound only if its plugin/preset combo is still unused, so two
   instances drawing at once cannot number the same combo twice. */
static int vst_sound_number(const char *name, int library, int program)
{
    open_sounds();
    if (!soundList) return 0;

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);
    int number = vst_combo_in(soundList, library, program) ? -1 : sound_append(soundList, name, 0);
    InterlockedExchange(&soundList->lock, 0);
    return number;
}

static long long unused_vst_weight(const SoundList *list, int only)
{
    long long total = 0;
    for (int i = 0; i < vstLibraryCount; i++) {
        if (only >= 0 && i != only) continue;
        if (!vstTastes[i]) continue;
        for (int j = 0; j < vstLibraryPresets[i]; j++)
            if (!vst_combo_in(list, i, j)) total += vstTastes[i][j];
    }
    return total;
}

/* One draw over every unused preset of every plugin, so a plugin's share of the
   lottery is the sum of its presets' tickets and the song never gets a duplicate
   VST/preset combo. */
static int pick_vst_sound(int only, int *library, int *program)
{
    open_sounds();
    if (soundList) while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);

    long long total = unused_vst_weight(soundList, only);
    int found = -1;
    if (total > 0) {
        long long ticket = (long long)(random_unit() * (double)total);
        for (int i = 0; i < vstLibraryCount && found < 0; i++) {
            if (only >= 0 && i != only) continue;
            if (!vstTastes[i]) continue;
            for (int j = 0; j < vstLibraryPresets[i]; j++) {
                if (vst_combo_in(soundList, i, j)) continue;
                if ((ticket -= vstTastes[i][j]) < 0) {
                    *library = i;
                    *program = j;
                    found = 0;
                    break;
                }
            }
        }
    }

    if (soundList) InterlockedExchange(&soundList->lock, 0);
    return found;
}

static int start_drawn_vst(void)
{
    if (!vstLibraryCount) return -1;

    for (;;) {
        int library = -1, program = -1, order[VST_MAX_PLUGINS], count = 0, tried = 0, retry = 0;

        if (pick_vst_sound(-1, &library, &program) == 0) order[count++] = library;
        for (int i = 0; i < vstLibraryCount; i++)
            if (i != library) order[count++] = i;
        shuffle(order + (library >= 0), count - (library >= 0));

        for (int i = 0; i < count; i++) {
            int chosen = order[i], preset = -1;
            if (chosen == library) preset = program;
            else if (vstLibraryPresets[chosen] > 0) {
                int pickedLibrary = -1;
                if (pick_vst_sound(chosen, &pickedLibrary, &preset) != 0) continue;
            } else if (vst_combo_in_song(chosen, -1)) continue;

            tried = 1;
            if (start_vst(chosen, preset, 0) != 0) continue;

            char name[SOUND_NAME];
            sound_name(name, sizeof name);
            int number = vst_sound_number(name, chosen, preset);
            if (number < 0) {
                suspend_vst_effect();
                retry = 1;
                break;
            }
            if (number > 0) g.soundNumber = number;
            log_trace("[%9.3f] new sound uses '%s'\n", vst_log_time(), vstNames[chosen]);
            return 0;
        }

        if (retry) continue;
        if (!tried) log_error("Every VST sound the song does not already have is used up.\n");
        else log_error("None of the %d loaded plugins could be started.\n", vstLibraryCount);
        return -1;
    }
}

static int vst_sound_available(void)
{
    open_sounds();
    if (soundList) while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);

    int available = unused_vst_weight(soundList, -1) > 0;
    for (int i = 0; !available && i < vstLibraryCount; i++)
        if (vstLibraryPresets[i] <= 0 && !vst_combo_in(soundList, i, -1)) available = 1;

    if (soundList) InterlockedExchange(&soundList->lock, 0);
    return available;
}

static void new_vst_sound(void)
{
    if (!vstLibraryCount) return;

    log_trace("[%9.3f] new VST sound draw\n", vst_log_time());
    vstProcessedWhileChanging = 0;
    vstChanging = 1;
    if (g.started) {
        g.asio->vtable->stop(g.asio);
        g.started = 0;
    }

    suspend_vst_effect();
    start_drawn_vst();

    if (g.asio->vtable->start(g.asio) != ASE_OK) {
        log_error("ASIOStart failed after changing the VST.\n");
        InterlockedExchange(&g.quit, 1);
    } else g.started = 1;
    vstChanging = 0;
    if (vstProcessedWhileChanging)
        log_trace("[%9.3f] plugin processed audio during the change\n", vst_log_time());
}

static int sound_number(const char *name, int seed)
{
    open_sounds();
    if (!soundList) return 0;

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);
    int number = sound_append(soundList, name, seed);
    InterlockedExchange(&soundList->lock, 0);
    return number;
}

/* An instrument is named by its MIDI input, the same identity its settings file has. */
static int instrument_slot(const char *name, int create)
{
    open_sounds();
    if (!soundList || !name[0]) return -1;

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);

    int count = (int)soundList->instrumentCount, slot = -1;
    for (int i = 0; i < count; i++)
        if (!_stricmp(soundList->instrument[i], name)) { slot = i; break; }

    if (slot < 0 && create && count < INSTRUMENT_MAX) {
        strncpy(soundList->instrument[count], name, MAX_PATH - 1);
        soundList->instrument[count][MAX_PATH - 1] = 0;
        soundList->last[count] = 0;
        slot = count;
        soundList->instrumentCount = count + 1;
    }

    InterlockedExchange(&soundList->lock, 0);
    return slot;
}

static int last_sound_number(void)
{
    int slot = instrumentMode && instrumentName ? instrument_slot(instrumentName, 0) : -1;
    return slot >= 0 ? soundList->last[slot] : 0;
}

static void remember_sound(int number)
{
    int slot = instrumentMode && instrumentName ? instrument_slot(instrumentName, 1) : -1;
    if (slot >= 0) soundList->last[slot] = number;
}

/* A running instrument instance leaves its sound and a heartbeat in its slot, so a
   stems instance can mute the stems that sound already covers and a crashed instance
   stops covering them within a couple of ticks. */
static void announce_instrument(void)
{
    if (!instrumentMode || !instrumentName) return;
    int slot = instrument_slot(instrumentName, 1);
    if (slot < 0) return;

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);
    soundList->pid[slot] = GetCurrentProcessId();
    soundList->beat[slot] = (LONGLONG)GetTickCount64();
    InterlockedExchange(&soundList->lock, 0);
}

static void withdraw_instrument(void)
{
    open_sounds();
    if (!soundList || !instrumentMode || !instrumentName) return;
    int slot = instrument_slot(instrumentName, 0);
    if (slot >= 0) soundList->pid[slot] = 0;
}

/* A running audio device leaves its driver name, input channel and a heartbeat, so a
   stems instance mutes only the takes that device input itself recorded and lets the
   other devices' and inputs' play. */
static void announce_audio_device(void)
{
    open_sounds();
    if (!soundList || playlistMode || instrumentMode || !g.nIn || !g.driverName[0]) return;

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);

    int channel = g.inCh[0] + 1;
    int count = (int)soundList->audioCount, slot = -1;
    for (int i = 0; i < count; i++)
        if ((int)soundList->audioChannel[i] == channel && !_stricmp(soundList->audio[i], g.driverName)) { slot = i; break; }
    if (slot < 0 && count < AUDIO_MAX) {
        strncpy(soundList->audio[count], g.driverName, MAX_PATH - 1);
        soundList->audio[count][MAX_PATH - 1] = 0;
        soundList->audioChannel[count] = channel;
        slot = count;
        soundList->audioCount = count + 1;
    }
    if (slot >= 0) {
        soundList->audioPid[slot] = GetCurrentProcessId();
        soundList->audioBeat[slot] = (LONGLONG)GetTickCount64();
    }

    InterlockedExchange(&soundList->lock, 0);
}

static void withdraw_audio_device(void)
{
    open_sounds();
    if (!soundList || !g.driverName[0]) return;

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);
    for (int i = 0; i < (int)soundList->audioCount; i++)
        if ((DWORD)soundList->audioPid[i] == GetCurrentProcessId() &&
            (int)soundList->audioChannel[i] == g.inCh[0] + 1 && !_stricmp(soundList->audio[i], g.driverName))
            soundList->audioPid[i] = 0;
    InterlockedExchange(&soundList->lock, 0);
}

static int sound_mode(int number)
{
    open_sounds();
    if (!soundList || number < 1 || number > (int)soundList->count) return MODE_AUDIO;

    char name[SOUND_NAME];
    memcpy(name, soundList->name[number - 1], SOUND_NAME);
    name[SOUND_NAME - 1] = 0;
    if (strstr(name, " drum samples")) return MODE_SAMPLES;
    if (!strncmp(name, "VST ", 4)) return MODE_SYNTH;
    return MODE_AUDIO;
}

/* Whether a running instrument or audio device instance collides with this stem. */
static int stem_muted(const wchar_t *file)
{
    open_sounds();
    if (!soundList) return 0;

    const wchar_t *name;
    int number = stem_parts(file, &name), mode = kind_mode(name);

    ULONGLONG now = GetTickCount64();
    if (mode == MODE_AUDIO) {
        wchar_t device[STEM_NAME];
        stem_device(file, device, STEM_NAME);
        for (int i = 0; i < (int)soundList->audioCount; i++) {
            if (!soundList->audioPid[i] || now - (ULONGLONG)soundList->audioBeat[i] > 2000) continue;
            if ((int)soundList->audioChannel[i] != number) continue;

            wchar_t live[STEM_NAME];
            MultiByteToWideChar(CP_ACP, 0, soundList->audio[i], -1, live, STEM_NAME);
            live[STEM_NAME - 1] = 0;
            if (same_audio_device(device, live)) return 1;
        }
        return 0;
    }

    for (int i = 0; i < (int)soundList->instrumentCount; i++) {
        if (!soundList->pid[i] || now - (ULONGLONG)soundList->beat[i] > 2000) continue;

        int playing = soundList->last[i];
        if (sound_mode(playing) != mode) continue;
        if (mode != MODE_SYNTH || playing == number) return 1;
    }
    return 0;
}

/* Length of the stems folder's parent, its separator included. */
static size_t project_root(const wchar_t *folder)
{
    size_t length = wcslen(folder);
    while (length > 3 && (folder[length - 1] == L'\\' || folder[length - 1] == L'/')) length--;
    while (length > 3 && folder[length - 1] != L'\\' && folder[length - 1] != L'/') length--;
    return length;
}

/* Windows dates a folder only when an entry directly inside it changes, and every write
   the app makes lands in a folder below the project, so the project is stamped by hand to
   hold its place at the top of a folder sorted by date modified. */
void stamp_folder(const wchar_t *folder)
{
    wchar_t *path = long_path(folder);
    if (!path) return;

    HANDLE handle = CreateFileW(path, FILE_WRITE_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(path);
    if (handle == INVALID_HANDLE_VALUE) return;

    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    SetFileTime(handle, NULL, NULL, &now);
    CloseHandle(handle);
}

static void stamp_project(const wchar_t *inside)
{
    wchar_t folder[1200];
    size_t root = project_root(inside);

    if (root <= 3 || root > sizeof folder / sizeof *folder) return;
    wmemcpy(folder, inside, root - 1);
    folder[root - 1] = 0;
    stamp_folder(folder);
}

/* song.json sits beside [palettes], one folder above the stems folder. An instrument
   takes the folder from the cue the stems instance publishes. */
static int song_path(wchar_t *out, size_t size)
{
    open_cue();
    const wchar_t *from = playlistMode ? playlistFolder : cue && cue->folder[0] ? cue->folder : NULL;
    if (!from) return -1;

    size_t length = project_root(from);
    if (length <= 3 || length + 10 > size) return -1;

    wmemcpy(out, from, length);
    wcscpy(out + length, L"song.json");
    return 0;
}

/* The mix is named after the project folder itself. */
static int mix_path(wchar_t *out, size_t size)
{
    if (!playlistFolder) return -1;

    size_t root = project_root(playlistFolder);
    size_t end = root;
    while (end > 3 && (playlistFolder[end - 1] == L'\\' || playlistFolder[end - 1] == L'/')) end--;
    size_t start = end;
    while (start > 3 && playlistFolder[start - 1] != L'\\' && playlistFolder[start - 1] != L'/') start--;
    if (end <= start || root + (end - start) + 5 > size) return -1;

    wmemcpy(out, playlistFolder, root);
    wmemcpy(out + root, playlistFolder + start, end - start);
    wcscpy(out + root + (end - start), L".wav");
    return 0;
}

/* A stems instance archives its project into [versions] as it starts, before it can
   change anything: the folder it plays, the sibling song.json and the master mix in
   the project folder. The archive is named after the time it started, so each run
   keeps its own, and audio is already compressed, so entries are stored. */

typedef struct {
    char name[512];
    uint32_t crc, size, offset;
} ZipEntry;

typedef struct {
    FILE *file;
    ZipEntry *entries;
    int count, alloc;
    uint32_t offset;
} ZipWriter;

static void zip_put16(FILE *file, unsigned value)
{
    fputc((int)(value & 0xff), file);
    fputc((int)((value >> 8) & 0xff), file);
}

static void zip_put32(FILE *file, uint32_t value)
{
    zip_put16(file, value & 0xffffu);
    zip_put16(file, value >> 16);
}

static uint32_t zip_crc(uint32_t crc, const unsigned char *bytes, size_t count)
{
    static uint32_t table[256];
    if (!table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t value = i;
            for (int bit = 0; bit < 8; bit++)
                value = value & 1 ? 0xedb88320u ^ (value >> 1) : value >> 1;
            table[i] = value;
        }
    }

    crc = ~crc;
    while (count--) crc = table[(crc ^ *bytes++) & 0xff] ^ (crc >> 8);
    return ~crc;
}

static void zip_add(ZipWriter *zip, const wchar_t *path, const char *name)
{
    if (zip->count == zip->alloc) {
        int alloc = zip->alloc ? zip->alloc * 2 : 16;
        ZipEntry *entries = realloc(zip->entries, (size_t)alloc * sizeof *entries);
        if (!entries) return;
        zip->entries = entries;
        zip->alloc = alloc;
    }

    FILE *in = _wfopen(path, L"rb");
    if (!in) {
        log_error("Could not archive '%ls'.\n", path);
        return;
    }

    ZipEntry *entry = &zip->entries[zip->count];
    snprintf(entry->name, sizeof entry->name, "%s", name);
    size_t nameLength = strlen(entry->name);
    entry->offset = zip->offset;

    zip_put32(zip->file, 0x04034b50);
    zip_put16(zip->file, 20);
    zip_put16(zip->file, 0x0800); /* UTF-8 names */
    zip_put16(zip->file, 0);      /* stored */
    zip_put16(zip->file, 0);      /* time */
    zip_put16(zip->file, 0);      /* date */
    long crcAt = ftell(zip->file);
    zip_put32(zip->file, 0);
    zip_put32(zip->file, 0);
    zip_put32(zip->file, 0);
    zip_put16(zip->file, (unsigned)nameLength);
    zip_put16(zip->file, 0); /* extra length */
    fwrite(entry->name, 1, nameLength, zip->file);

    unsigned char buffer[65536];
    uint32_t crc = 0, size = 0;
    size_t read;
    while ((read = fread(buffer, 1, sizeof buffer, in)) > 0) {
        crc = zip_crc(crc, buffer, read);
        fwrite(buffer, 1, read, zip->file);
        size += (uint32_t)read;
    }
    fclose(in);

    long end = ftell(zip->file);
    fseek(zip->file, crcAt, SEEK_SET);
    zip_put32(zip->file, crc);
    zip_put32(zip->file, size);
    zip_put32(zip->file, size);
    fseek(zip->file, end, SEEK_SET);

    entry->crc = crc;
    entry->size = size;
    zip->offset = (uint32_t)end;
    zip->count++;
}

static void zip_add_folder(ZipWriter *zip, const wchar_t *folder, const char *prefix)
{
    size_t length = wcslen(folder);
    wchar_t *pattern = malloc((length + 3) * sizeof *pattern);
    if (!pattern) return;
    swprintf(pattern, length + 3, L"%ls\\*", folder);

    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find == INVALID_HANDLE_VALUE) return;

    do {
        if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..")) continue;

        size_t nameLength = wcslen(entry.cFileName);
        wchar_t *path = malloc((length + nameLength + 2) * sizeof *path);
        if (!path) continue;
        swprintf(path, length + nameLength + 2, L"%ls\\%ls", folder, entry.cFileName);

        char narrow[STEM_NAME + 1], name[512];
        WideCharToMultiByte(CP_UTF8, 0, entry.cFileName, -1, narrow, sizeof narrow, NULL, NULL);
        int written = snprintf(name, sizeof name, "%s/%s", prefix, narrow);
        if (written > 0 && written < (int)sizeof name) {
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) zip_add_folder(zip, path, name);
            else zip_add(zip, path, name);
        }
        free(path);
    } while (FindNextFileW(find, &entry));
    FindClose(find);
}

static void zip_finish(ZipWriter *zip)
{
    uint32_t start = zip->offset;
    for (int i = 0; i < zip->count; i++) {
        ZipEntry *entry = &zip->entries[i];
        size_t nameLength = strlen(entry->name);

        zip_put32(zip->file, 0x02014b50);
        zip_put16(zip->file, 20);
        zip_put16(zip->file, 20);
        zip_put16(zip->file, 0x0800);
        zip_put16(zip->file, 0);
        zip_put16(zip->file, 0);
        zip_put16(zip->file, 0);
        zip_put32(zip->file, entry->crc);
        zip_put32(zip->file, entry->size);
        zip_put32(zip->file, entry->size);
        zip_put16(zip->file, (unsigned)nameLength);
        zip_put16(zip->file, 0);
        zip_put16(zip->file, 0);
        zip_put16(zip->file, 0);
        zip_put16(zip->file, 0);
        zip_put32(zip->file, 0);
        zip_put32(zip->file, entry->offset);
        fwrite(entry->name, 1, nameLength, zip->file);
    }

    long end = ftell(zip->file);
    zip_put32(zip->file, 0x06054b50);
    zip_put16(zip->file, 0);
    zip_put16(zip->file, 0);
    zip_put16(zip->file, (unsigned)zip->count);
    zip_put16(zip->file, (unsigned)zip->count);
    zip_put32(zip->file, (uint32_t)end - start);
    zip_put32(zip->file, start);
    zip_put16(zip->file, 0);

    fclose(zip->file);
    free(zip->entries);
}

static uint16_t zip_get16(const unsigned char *bytes)
{
    return (uint16_t)(bytes[0] | bytes[1] << 8);
}

static uint32_t zip_get32(const unsigned char *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 |
           (uint32_t)bytes[3] << 24;
}

typedef struct {
    char name[512];
    uint32_t crc, size, compressed, local, centralOffset, centralSize, localSize, dataOffset, newLocal;
    uint16_t method;
    int drop;
} ArchiveEntry;

static int zip_copy(FILE *in, FILE *out, uint32_t offset, uint32_t size)
{
    unsigned char buffer[65536];
    if (_fseeki64(in, offset, SEEK_SET)) return 0;
    while (size) {
        size_t count = size < sizeof buffer ? size : sizeof buffer;
        if (fread(buffer, 1, count, in) != count || fwrite(buffer, 1, count, out) != count)
            return 0;
        size -= (uint32_t)count;
    }
    return 1;
}

static int zip_same(FILE *a, uint32_t aOffset, FILE *b, uint32_t bOffset, uint32_t size)
{
    if (!size) return 1;
    unsigned char *buffer = malloc(131072);
    if (!buffer) return 0;
    unsigned char *left = buffer, *right = buffer + 65536;
    int same = 1;
    if (_fseeki64(a, aOffset, SEEK_SET) || _fseeki64(b, bOffset, SEEK_SET)) same = 0;
    while (same && size) {
        size_t count = size < 65536 ? size : 65536;
        if (fread(left, 1, count, a) != count || fread(right, 1, count, b) != count ||
            memcmp(left, right, count)) same = 0;
        size -= (uint32_t)count;
    }
    free(buffer);
    return same;
}

static int zip_read_entries(FILE *file, ArchiveEntry **outEntries, int *outCount)
{
    *outEntries = NULL;
    *outCount = 0;

    if (_fseeki64(file, 0, SEEK_END)) return -1;
    long long length = _ftelli64(file);
    if (length < 22 || length > 0xffffffffLL) return -1;

    long long tailLength = length < 65557 ? length : 65557;
    unsigned char *tail = malloc((size_t)tailLength);
    if (!tail) return -1;
    if (_fseeki64(file, length - tailLength, SEEK_SET) ||
        fread(tail, 1, (size_t)tailLength, file) != (size_t)tailLength) {
        free(tail);
        return -1;
    }

    long long endAt = -1;
    for (long long at = tailLength - 22; at >= 0; at--) {
        if (zip_get32(tail + at) != 0x06054b50) continue;
        if (zip_get16(tail + at + 20) != tailLength - at - 22) continue;
        endAt = at;
        break;
    }
    if (endAt < 0) {
        free(tail);
        return -1;
    }

    unsigned char *end = tail + endAt;
    unsigned disk = zip_get16(end + 4), centralDisk = zip_get16(end + 6);
    unsigned entriesOnDisk = zip_get16(end + 8), entries = zip_get16(end + 10);
    uint32_t centralDirSize = zip_get32(end + 12);
    long long centralStart = zip_get32(end + 16);
    free(tail);
    if (disk || centralDisk || entriesOnDisk != entries || entries == 0xffffu ||
        centralStart + (long long)centralDirSize > length) return -1;
    if (!entries) return 0;

    ArchiveEntry *list = calloc(entries, sizeof *list);
    if (!list) return -1;
    long long centralEnd = centralStart + (long long)centralDirSize;
    long long at = centralStart;
    for (unsigned i = 0; i < entries; i++) {
        unsigned char header[46];
        if (at + 46 > centralEnd || _fseeki64(file, at, SEEK_SET) ||
            fread(header, 1, 46, file) != 46 || zip_get32(header) != 0x02014b50) goto fail;

        unsigned flags = zip_get16(header + 8);
        unsigned nameLength = zip_get16(header + 28), extraLength = zip_get16(header + 30);
        unsigned commentLength = zip_get16(header + 32);
        uint32_t compressed = zip_get32(header + 20), size = zip_get32(header + 24);
        uint32_t local = zip_get32(header + 42);
        if ((flags & (1u | 8u | 64u)) || nameLength >= 512 || zip_get16(header + 34) ||
            compressed == 0xffffffffu || size == 0xffffffffu || local == 0xffffffffu)
            goto fail;

        long long centralSize = 46 + (long long)nameLength + extraLength + commentLength;
        if (at + centralSize > centralEnd) goto fail;
        ArchiveEntry *entry = &list[i];
        entry->crc = zip_get32(header + 16);
        entry->size = size;
        entry->compressed = compressed;
        entry->method = zip_get16(header + 10);
        entry->local = local;
        entry->centralOffset = (uint32_t)at;
        entry->centralSize = (uint32_t)centralSize;

        if (_fseeki64(file, at + 46, SEEK_SET) ||
            fread(entry->name, 1, nameLength, file) != nameLength) goto fail;
        entry->name[nameLength] = 0;

        unsigned char localHeader[30];
        if (_fseeki64(file, local, SEEK_SET) ||
            fread(localHeader, 1, 30, file) != 30 || zip_get32(localHeader) != 0x04034b50)
            goto fail;
        long long dataOffset = (long long)local + 30 + zip_get16(localHeader + 26) +
                               zip_get16(localHeader + 28);
        if (dataOffset + compressed > centralStart) goto fail;
        entry->dataOffset = (uint32_t)dataOffset;
        entry->localSize = (uint32_t)(dataOffset + compressed - local);
        at += centralSize;
    }
    *outEntries = list;
    *outCount = (int)entries;
    return 0;

fail:
    free(list);
    return -1;
}

static int zip_entry_matches(FILE *fresh, const ZipEntry *match, FILE *old,
                             const ArchiveEntry *entry)
{
    if (entry->method != 0 || entry->compressed != entry->size) return 0;
    if (entry->crc != match->crc || entry->size != match->size) return 0;
    uint32_t data = match->offset + 30u + (uint32_t)strlen(match->name);
    return zip_same(fresh, data, old, entry->dataOffset, entry->size);
}

static int zip_stem_matches(FILE *fresh, const ZipEntry *stems, int stemCount,
                            FILE *old, const ArchiveEntry *entry)
{
    for (int i = 0; i < stemCount; i++)
        if (zip_entry_matches(fresh, &stems[i], old, entry)) return 1;
    return 0;
}

static void archive_clean_zip(const wchar_t *path, FILE *fresh,
                              const ZipEntry *stems, int stemCount, const ZipEntry *master)
{
    FILE *file = _wfopen(path, L"rb");
    if (!file) return;

    ArchiveEntry *entries;
    int count;
    if (zip_read_entries(file, &entries, &count) != 0) {
        fclose(file);
        return;
    }

    int dropped = 0;
    for (int i = 0; i < count; i++) {
        ArchiveEntry *entry = &entries[i];
        size_t nameLength = strlen(entry->name);
        if (!nameLength || entry->name[nameLength - 1] == '/') continue;
        int inside = strchr(entry->name, '/') != NULL;
        if ((inside && zip_stem_matches(fresh, stems, stemCount, file, entry)) ||
            (!inside && master && zip_entry_matches(fresh, master, file, entry))) {
            entry->drop = 1;
            dropped++;
        }
    }
    if (!dropped) {
        fclose(file);
        free(entries);
        return;
    }

    size_t length = wcslen(path);
    wchar_t *temp = malloc((length + 5) * sizeof *temp);
    FILE *out = NULL;
    if (temp) {
        swprintf(temp, length + 5, L"%ls.tmp", path);
        out = _wfopen(temp, L"wb");
    }
    if (!out) {
        log_error("Could not rewrite archive '%ls'.\n", path);
        free(temp);
        fclose(file);
        free(entries);
        return;
    }

    int ok = 1;
    uint32_t offset = 0;
    unsigned kept = 0;
    for (int i = 0; i < count && ok; i++) {
        ArchiveEntry *entry = &entries[i];
        if (entry->drop) continue;
        entry->newLocal = offset;
        if (!zip_copy(file, out, entry->local, entry->localSize)) {
            ok = 0;
            break;
        }
        offset += entry->localSize;
        kept++;
    }
    uint32_t centralStart = offset;
    for (int i = 0; i < count && ok; i++) {
        ArchiveEntry *entry = &entries[i];
        if (entry->drop) continue;
        unsigned char header[46];
        if (_fseeki64(file, entry->centralOffset, SEEK_SET) ||
            fread(header, 1, 46, file) != 46) {
            ok = 0;
            break;
        }
        write_u32(header + 42, entry->newLocal);
        if (fwrite(header, 1, 46, out) != 46 ||
            !zip_copy(file, out, entry->centralOffset + 46, entry->centralSize - 46)) {
            ok = 0;
            break;
        }
        offset += entry->centralSize;
    }
    uint32_t centralSize = offset - centralStart;
    if (ok) {
        zip_put32(out, 0x06054b50);
        zip_put16(out, 0);
        zip_put16(out, 0);
        zip_put16(out, kept);
        zip_put16(out, kept);
        zip_put32(out, centralSize);
        zip_put32(out, centralStart);
        zip_put16(out, 0);
    }
    if (fclose(out)) ok = 0;
    fclose(file);
    if (ok) ok = MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (ok) log_trace("removed %d duplicate file(s) from '%ls'\n", dropped, path);
    else {
        DeleteFileW(temp);
        log_error("Could not rewrite archive '%ls'.\n", path);
    }
    free(temp);
    free(entries);
}

static void archive_clean(const wchar_t *versions, const wchar_t *archive,
                          const ZipEntry *stems, int stemCount, const ZipEntry *master)
{
    FILE *fresh = _wfopen(archive, L"rb");
    if (!fresh) return;
    const wchar_t *name = wcsrchr(archive, L'\\');
    name = name ? name + 1 : archive;

    size_t length = wcslen(versions);
    wchar_t *pattern = malloc((length + 7) * sizeof *pattern);
    if (!pattern) {
        fclose(fresh);
        return;
    }
    swprintf(pattern, length + 7, L"%ls\\*.zip", versions);
    wchar_t **paths = NULL;
    int count = 0, alloc = 0;
    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                !_wcsicmp(entry.cFileName, name)) continue;
            if (count == alloc) {
                int grown = alloc ? alloc * 2 : 16;
                wchar_t **more = realloc(paths, (size_t)grown * sizeof *more);
                if (!more) break;
                paths = more;
                alloc = grown;
            }
            size_t pathLength = length + wcslen(entry.cFileName) + 2;
            wchar_t *path = malloc(pathLength * sizeof *path);
            if (!path) break;
            swprintf(path, pathLength, L"%ls\\%ls", versions, entry.cFileName);
            paths[count++] = path;
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }

    for (int i = 0; i < count; i++) {
        archive_clean_zip(paths[i], fresh, stems, stemCount, master);
        free(paths[i]);
    }
    free(paths);
    fclose(fresh);
}

static void archive_stems(const wchar_t *folder)
{
    wchar_t project[STEM_NAME + 1], stems[STEM_NAME + 1], song[1400], master[1400];
    wchar_t versions[1400], archive[1400], stamp[40];
    SYSTEMTIME now;
    size_t root = project_root(folder), end = wcslen(folder);
    while (end > 3 && (folder[end - 1] == L'\\' || folder[end - 1] == L'/')) end--;

    size_t stemsStart = end;
    while (stemsStart > 3 && folder[stemsStart - 1] != L'\\' && folder[stemsStart - 1] != L'/') stemsStart--;
    size_t projectEnd = root ? root - 1 : 0, projectStart = projectEnd;
    while (projectStart > 3 && folder[projectStart - 1] != L'\\' && folder[projectStart - 1] != L'/') projectStart--;

    size_t projectLength = projectEnd - projectStart, stemsLength = end - stemsStart;
    if (root <= 4 || projectEnd <= projectStart || !stemsLength) return;
    if (projectLength > STEM_NAME || stemsLength > STEM_NAME || root + projectLength + 20 > 1400) return;

    wmemcpy(project, folder + projectStart, projectLength);
    project[projectLength] = 0;
    wmemcpy(stems, folder + stemsStart, stemsLength);
    stems[stemsLength] = 0;
    wmemcpy(song, folder, root);
    wcscpy(song + root, L"song.json");
    wmemcpy(versions, folder, root);
    wcscpy(versions + root, L"[versions]");
    GetLocalTime(&now);
    swprintf(stamp, 40, L"%04d-%02d-%02d-%02d-%02d-%02d",
             now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    swprintf(archive, 1400, L"%ls\\%ls.zip", versions, stamp);
    swprintf(master, 1400, L"%.*ls%ls.wav", (int)root, folder, project);

    make_folders(versions);
    FILE *file = _wfopen(archive, L"wb");
    if (!file) {
        log_error("Could not write '%ls'.\n", archive);
        return;
    }

    ZipWriter zip;
    memset(&zip, 0, sizeof zip);
    zip.file = file;

    char folderName[STEM_NAME + 1], projectName[STEM_NAME + 1], entry[STEM_NAME + 16];
    WideCharToMultiByte(CP_UTF8, 0, stems, -1, folderName, sizeof folderName, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, project, -1, projectName, sizeof projectName, NULL, NULL);
    zip_add_folder(&zip, folder, folderName);
    int stemCount = zip.count;
    ZipEntry *archivedStems = NULL;
    if (stemCount) {
        archivedStems = malloc((size_t)stemCount * sizeof *archivedStems);
        if (archivedStems)
            memcpy(archivedStems, zip.entries, (size_t)stemCount * sizeof *archivedStems);
        else stemCount = 0;
    }

    if (GetFileAttributesW(song) != INVALID_FILE_ATTRIBUTES) zip_add(&zip, song, "song.json");
    snprintf(entry, sizeof entry, "%s.wav", projectName);
    ZipEntry archivedMaster;
    int hasMaster = 0;
    if (GetFileAttributesW(master) != INVALID_FILE_ATTRIBUTES) {
        int before = zip.count;
        zip_add(&zip, master, entry);
        if (zip.count > before) {
            archivedMaster = zip.entries[zip.count - 1];
            hasMaster = 1;
        }
    }
    zip_finish(&zip);
    if (stemCount || hasMaster) {
        archive_clean(versions, archive, archivedStems, stemCount,
                      hasMaster ? &archivedMaster : NULL);
        free(archivedStems);
    }
    stamp_project(folder);
    log_trace("archived the project into '%ls'\n", archive);
}

static const char *song_field(const char *at, char *key, size_t size)
{
    at = json_text(skip_space(at), key, size);
    if (!at) return NULL;

    at = skip_space(at);
    if (*at++ != ':') return NULL;
    return skip_space(at);
}

/* The sounds are keyed by their number and written in that order, so a number names the
   same sound in every take. A drum sound carries the seed that draws its set. */
static int load_song_sounds(const char *object, char **names, int **seeds)
{
    const char *at = skip_space(object);
    if (*at++ != '{') return 0;

    int count = 0;
    for (;;) {
        char key[16];
        at = skip_space(at);
        if (*at == '}' || !*at) break;

        at = json_text(at, key, sizeof key);
        if (!at) return count;

        at = skip_space(at);
        if (*at++ != ':') return count;

        char name[SOUND_NAME] = "";
        at = json_text(skip_space(at), name, sizeof name);
        if (!at || !name[0]) return count;

        int seed = 0;
        const char *mark = strstr(name, ", seed ");
        if (mark) {
            seed = (int)strtol(mark + 7, NULL, 10);
            name[mark - name] = 0;
        }

        char *grownNames = realloc(*names, (size_t)(count + 1) * SOUND_NAME);
        if (!grownNames) return count;
        *names = grownNames;
        int *grownSeeds = realloc(*seeds, (size_t)(count + 1) * sizeof *grownSeeds);
        if (!grownSeeds) return count;
        *seeds = grownSeeds;
        memcpy(*names + (size_t)count * SOUND_NAME, name, SOUND_NAME);
        (*seeds)[count++] = seed;

        at = skip_space(at);
        if (*at == ',') { at++; continue; }
        break;
    }
    return count;
}

static void load_song_instruments(const char *array)
{
    const char *at = skip_space(array);
    if (*at++ != '[') return;

    for (;;) {
        at = skip_space(at);
        if (*at == ']' || !*at) return;
        if (*at++ != '{') return;

        char instrument[MAX_PATH] = "";
        int number = 0;
        for (;;) {
            char key[16];
            at = song_field(at, key, sizeof key);
            if (!at) return;

            if (!strcmp(key, "instrument")) {
                at = json_text(at, instrument, sizeof instrument);
                if (!at) return;
            } else if (!strcmp(key, "sound")) {
                char *end;
                number = (int)strtol(at, &end, 10);
                if (end == at) return;
                at = end;
            } else return;

            at = skip_space(at);
            if (*at == ',') { at++; continue; }
            if (*at++ != '}') return;
            break;
        }

        if (instrument[0]) {
            int slot = instrument_slot(instrument, 1);
            if (slot >= 0) soundList->last[slot] = number;
        }

        at = skip_space(at);
        if (*at != ',') return;
        at++;
    }
}

/* A song keeps the scale it was played in, so every instrument of it plays that one. */
static void load_song_scale(const char *object)
{
    char name[SCALE_NAME] = "", key[8] = "";
    const char *value = json_value(object, "scale");
    if (!value || !json_text(value, name, sizeof name)) return;
    value = json_value(object, "key");
    if (!value) value = json_value(object, "root");  /* songs written before the key's rename */
    if (!value || !json_text(value, key, sizeof key)) return;

    int pitch = pitch_class(key);
    for (size_t i = 0; pitch >= 0 && i < sizeof scales / sizeof *scales; i++)
        if (!_stricmp(scales[i].name, name)) {
            publish_scale(scale_root_mask(scale_mask(scales[i].pitches), pitch), pitch, scales[i].name);
            return;
        }
}

/* Reads the song's transcript: each entry is the stem it entered as and its start and
   end on one pass of the song, in song milliseconds. */
static void load_song_transcript(const char *array)
{
    const char *at = array + 1;

    transcript_clear();
    for (;;) {
        char sound[STEM_NAME * 4], key[24];
        double from = 0.0, to = 0.0;
        int hasSound = 0, hasFrom = 0, hasTo = 0;

        at = skip_space(at);
        if (!*at || *at == ']') return;
        if (*at++ != '{') return;
        for (;;) {
            at = skip_space(at);
            if (*at == '}') {
                at++;
                break;
            }
            at = json_text(at, key, sizeof key);
            if (!at) return;
            at = skip_space(at);
            if (*at++ != ':') return;
            at = skip_space(at);
            if (!strcmp(key, "sound")) {
                at = json_text(at, sound, sizeof sound);
                if (!at) return;
                hasSound = 1;
            } else {
                char *end = NULL;
                double value = strtod(at, &end);

                if (end == at) return;
                at = end;
                if (!strcmp(key, "from")) { from = value; hasFrom = 1; }
                else if (!strcmp(key, "to")) { to = value; hasTo = 1; }
            }
            at = skip_space(at);
            if (*at == ',') at++;
            else if (*at != '}') return;
        }
        /* Spans saved before the units were fixed hold seconds, so they read as a few ms. */
        if (hasSound && hasFrom && hasTo && to - from >= 100.0) {
            wchar_t wide[STEM_NAME];

            MultiByteToWideChar(CP_ACP, 0, sound, -1, wide, STEM_NAME);
            wide[STEM_NAME - 1] = 0;
            transcript_add(wide, from, to);
        }
        at = skip_space(at);
        if (*at == ',') at++;
        else if (*at != ']') return;
    }
}

/* The chosen loop is two floating-point seconds, the start and the end. Anything
   else, including a start that is not before the end, leaves the whole song looping. */
static int parse_song_loop(const char *array, double loop[2])
{
    if (!array || *array != '[') return 0;

    const char *at = skip_space(array + 1);
    char *end = NULL;
    loop[0] = strtod(at, &end);
    if (end == at) return 0;
    at = skip_space(end);
    if (*at != ',') return 0;
    at = skip_space(at + 1);
    loop[1] = strtod(at, &end);
    if (end == at) return 0;
    at = skip_space(end);
    if (*at != ']' || !isfinite(loop[0]) || !isfinite(loop[1]) || !(loop[0] < loop[1])) return 0;
    return 1;
}

/* The stems instance reads the song it is resuming, so every instrument can take its
   sound back and the numbers in the old sounds files keep naming the same sounds. */
static void load_song(void)
{
    wchar_t path[1100];
    if (song_path(path, sizeof path / sizeof *path) != 0) return;

    open_sounds();
    if (!soundList) return;

    songLoopSet = 0;
    FILE *file = _wfopen(path, L"rb");
    if (!file) {
        songReady = 1;
        return;
    }

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *text = size > 0 ? malloc((size_t)size + 1) : NULL;
    if (text) text[fread(text, 1, (size_t)size, file)] = 0;
    fclose(file);
    if (!text) return;

    char *names = NULL;
    int *seeds = NULL, count = 0;
    const char *sounds = json_value(text, "sounds");
    if (sounds && *sounds == '{') count = load_song_sounds(sounds, &names, &seeds);

    /* The song's file is the numbering, so a session holding other sounds gives way to it. */
    int adopt = !soundList->count;
    if (!adopt && count) {
        adopt = (int)soundList->count < count;
        for (int i = 0; !adopt && i < count; i++)
            if (strcmp(soundList->name[i], names + (size_t)i * SOUND_NAME)) adopt = 1;
        if (adopt) {
            soundList->count = 0;
            soundList->instrumentCount = 0;
        }
    }
    if (adopt)
        for (int i = 0; i < count; i++) sound_number(names + (size_t)i * SOUND_NAME, seeds[i]);

    const char *instruments = json_value(text, "instruments");
    if (instruments && *instruments == '[') load_song_instruments(instruments);

    const char *scale = json_value(text, "random_scale");
    if (scale && *scale == '{') load_song_scale(scale);

    const char *transcript = json_value(text, "transcript");
    if (transcript && *transcript == '[') load_song_transcript(transcript);
    else transcript_clear();

    songLoopSet = parse_song_loop(json_value(text, "loop"), songLoop);

    const char *exported = json_value(text, "export");
    songExport = !exported || *exported != '0';
    songReady = 1;

    free(names);
    free(seeds);
    free(text);
}

/* The crucible worker moves the loop when it pads a take before the origin; every
   other instance reads it back before saving so an older loop is not written over it. */
static int read_song_loop(const wchar_t *folder, double loop[2])
{
    wchar_t path[1100];
    if (folder) {
        size_t length = project_root(folder);
        if (length <= 3 || length + 10 > sizeof path / sizeof *path) return 0;
        wmemcpy(path, folder, length);
        wcscpy(path + length, L"song.json");
    } else if (song_path(path, sizeof path / sizeof *path) != 0) return 0;

    FILE *file = _wfopen(path, L"rb");
    if (!file) return 0;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *text = size > 0 ? malloc((size_t)size + 1) : NULL;
    if (text) text[fread(text, 1, (size_t)size, file)] = 0;
    fclose(file);
    if (!text) return 0;

    int found = parse_song_loop(json_value(text, "loop"), loop);
    free(text);
    return found;
}

static void load_song_loop(void)
{
    double loop[2];
    if (!read_song_loop(NULL, loop)) return;
    songLoop[0] = loop[0];
    songLoop[1] = loop[1];
    songLoopSet = 1;
}

static void save_song(void)
{
    wchar_t path[1100];
    open_sounds();
    if (!songLive || !songReady || !soundList || song_path(path, sizeof path / sizeof *path) != 0) return;
    if (playlistMode) follow_song_loop();
    if (!crucibleWorker) load_song_loop();

    FILE *file = _wfopen(path, L"wb");
    if (!file) {
        log_error("Could not write '%ls'.\n", path);
        return;
    }

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);

    TranscriptEntry *entries = NULL;
    int transcript = 0;

    open_transcript();
    if (transcriptList) {
        transcript_lock();
        transcript = (int)transcriptList->count;
        if (transcript) {
            entries = malloc((size_t)transcript * sizeof *entries);
            if (entries) memcpy(entries, transcriptList->entries, (size_t)transcript * sizeof *entries);
            else transcript = 0;
        }
        transcript_unlock();
    }

    int count = (int)soundList->count;
    fputs("{\n  \"sounds\": {", file);
    for (int i = 0; i < count; i++) {
        fprintf(file, "%s\n    \"%d\": ", i ? "," : "", i + 1);
        char entry[SOUND_NAME + 24];
        snprintf(entry, sizeof entry, "%s, seed %d", soundList->name[i], (int)soundList->seed[i]);
        json_write_text(file, soundList->seed[i] ? entry : soundList->name[i]);
    }

    int instruments = (int)soundList->instrumentCount;
    fprintf(file, "%s},\n  \"instruments\": [", count ? "\n  " : "");
    for (int i = 0; i < instruments; i++) {
        fprintf(file, "%s\n    { \"instrument\": ", i ? "," : "");
        json_write_text(file, soundList->instrument[i]);
        fprintf(file, ", \"sound\": %d }", soundList->last[i]);
    }
    fprintf(file, "%s]", instruments ? "\n  " : "");
    if (cue && cue->scale_mask)
        fprintf(file, ",\n  \"random_scale\": { \"scale\": \"%s\", \"key\": \"%s\" }",
                cue->scale_name, pitch_name((int)cue->scale_root));
    if (!songExport) fputs(",\n  \"export\": 0", file);
    if (songLoopSet)
        fprintf(file, ",\n  \"loop\": [%.6f, %.6f]", songLoop[0], songLoop[1]);
    if (transcript) {
        fputs(",\n  \"transcript\": [", file);
        for (int i = 0; i < transcript; i++) {
            char sound[STEM_NAME * 4];

            WideCharToMultiByte(CP_ACP, 0, entries[i].sound, -1, sound, sizeof sound, NULL, NULL);
            fprintf(file, "%s\n    { \"sound\": ", i ? "," : "");
            json_write_text(file, sound);
            fprintf(file, ", \"from\": %.3f, \"to\": %.3f }", entries[i].from, entries[i].to);
        }
        fputs("\n  ]", file);
    }
    fputs("\n}\n", file);

    free(entries);
    int failed = ferror(file);
    fclose(file);
    InterlockedExchange(&soundList->lock, 0);
    if (failed) log_error("Could not write '%ls'.\n", path);
    else {
        log_trace("wrote %ls\n", path);
        stamp_project(path);
    }
}

typedef struct {
    const float *samples;
    drwav_uint64 frames;
    unsigned channels;
} MixStem;

/* A stem on the output's channel, silent past its end. */
static float mix_sample(const MixStem *stem, drwav_uint64 frame, int output)
{
    if (frame >= stem->frames) return 0.0f;
    return stem->samples[(size_t)frame * stem->channels + (size_t)output % stem->channels];
}

/* The finished mix also lands in the works library, when that folder is there. */
static void copy_mix(const wchar_t *path)
{
    static const wchar_t works[] = L"D:\\[Library]\\[Audio]\\[Works]";
    DWORD attributes = GetFileAttributesW(works);
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) return;

    const wchar_t *name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    wchar_t target[1200];
    int written = swprintf(target, 1200, L"%ls\\%ls", works, name);
    if (written < 0 || written >= 1200) return;

    if (CopyFileW(path, target, FALSE)) log_trace("copied %ls\n", target);
    else log_error("Could not copy '%ls' (error %lu).\n", target, GetLastError());
}

/* Every stem file in the folder, peak-normalized to 1 and written beside song.json
   when the stems instance closes. Stems already loaded are reused, so only a take
   that never reached a loop point is decoded again. */
static void write_mix(void)
{
    wchar_t path[1100], file[1100];
    MixStem mixes[QUEUE_FILES];
    float *decoded[QUEUE_FILES] = {0};
    unsigned rate = 0;
    int count = 0;

    if (mix_path(path, sizeof path / sizeof *path) != 0) return;

    size_t length = wcslen(playlistFolder);
    wchar_t *pattern = malloc((length + 3) * sizeof *pattern);
    if (!pattern) return;
    swprintf(pattern, length + 3, L"%ls\\*", playlistFolder);

    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (find == INVALID_HANDLE_VALUE) return;

    do {
        if (count == QUEUE_FILES) break;
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_audio_name(entry.cFileName)) continue;
        int written = swprintf(file, sizeof file / sizeof *file, L"%ls\\%ls", playlistFolder, entry.cFileName);
        if (written < 0 || written >= (int)(sizeof file / sizeof *file)) continue;

        const Track *track = NULL;
        for (int i = 0; i < stemCount && !track; i++)
            if (stemFiles[i] && stems[i].frames && !_wcsicmp(stemFiles[i], file)) track = &stems[i];

        Track fresh;
        if (!track) {
            if (decode_track(&fresh, file) != 0) continue;
            decoded[count] = fresh.samples;
            track = &fresh;
        }

        MixStem *mix = &mixes[count];
        mix->samples = track->samples;
        mix->frames = track->frames;
        mix->channels = track->channels;
        if (!rate) rate = track->rate;
        count++;
    } while (FindNextFileW(find, &entry));
    FindClose(find);

    drwav_uint64 frames = 0;
    for (int i = 0; i < count; i++)
        if (mixes[i].frames > frames) frames = mixes[i].frames;

    if (count && rate && frames) {
        float peak = 0.0f;
        for (drwav_uint64 at = 0; at < frames; at++)
            for (int output = 0; output < 2; output++) {
                float value = 0.0f;
                for (int i = 0; i < count; i++) value += mix_sample(&mixes[i], at, output);
                float magnitude = fabsf(value);
                if (magnitude > peak) peak = magnitude;
            }

        drwav_data_format format;
        memset(&format, 0, sizeof format);
        format.container = drwav_container_riff;
        format.format = DR_WAVE_FORMAT_PCM;
        format.channels = 2;
        format.sampleRate = rate;
        format.bitsPerSample = 16;

        float *sums = malloc(MIX_BLOCK * 2 * sizeof *sums);
        drwav_int16 *block = malloc(MIX_BLOCK * 2 * sizeof *block);
        drwav wav;
        if (!sums || !block || !drwav_init_file_write_w(&wav, path, &format, NULL)) {
            log_error("Could not write '%ls'.\n", path);
            free(sums);
            free(block);
        } else {
            float scale = peak > 0.0f ? 1.0f / peak : 1.0f;
            for (drwav_uint64 at = 0; at < frames; ) {
                drwav_uint64 want = frames - at < MIX_BLOCK ? frames - at : MIX_BLOCK;
                for (drwav_uint64 i = 0; i < want; i++)
                    for (int output = 0; output < 2; output++) {
                        float value = 0.0f;
                        for (int s = 0; s < count; s++) value += mix_sample(&mixes[s], at + i, output);
                        sums[i * 2 + output] = value * scale;
                    }
                drwav_f32_to_s16(block, sums, (size_t)(want * 2));
                drwav_write_pcm_frames(&wav, want, block);
                at += want;
            }
            drwav_uninit(&wav);
            free(sums);
            free(block);
            log_trace("wrote %ls\n", path);
            copy_mix(path);
            stamp_project(path);
        }
    }

    for (int i = 0; i < count; i++) free(decoded[i]);
}

/* An instrument that is already running when a stems instance starts, or that starts
   while one plays, takes the song's sounds on as soon as its folder is known. */
static void sync_song(void)
{
    static wchar_t tried[1100];
    wchar_t path[1100];

    if (songReady || song_path(path, sizeof path / sizeof *path) != 0 || !wcscmp(tried, path)) return;
    wcscpy(tried, path);
    load_song();
}

/* A sound is named after its plugin's file, not the name the plugin reports for itself:
   one form everywhere, and nothing has to be asked of the plugin to print a sound. */
static void sound_name(char *out, size_t size)
{
    out[0] = 0;
    if (g.samplesSound) snprintf(out, size, "%d drum samples", drumCount);
    else if (vstEffect) {
        char name[VST_NAME];
        snprintf(name, sizeof name, "%s", vstActiveLibrary >= 0 ? vstNames[vstActiveLibrary] : "");
        char *dot = strrchr(name, '.');
        if (dot) *dot = 0;

        char octave[24] = "";
        if (vstOctave) snprintf(octave, sizeof octave, ", octave %+d", vstOctave);
        if (vstPresetCount > 0)
            snprintf(out, size, "VST %s, preset %d/%d%s", name[0] ? name : "plugin", vstProgram + 1,
                     vstPresetCount, octave);
        else
            snprintf(out, size, "VST %s, default preset%s", name[0] ? name : "plugin", octave);
    }
}

/* A sound saved before the file name was used stored the name the plugin reports, which
   usually differs from the file name only by punctuation or a trailing "Plugin": "TAL
   NoiseMaker Plugin" in TAL-NoiseMaker.dll. Comparing the names restores such a sound
   without building an instance of every plugin in the folder to ask which one it is. */
static int same_plugin(const char *file, const char *name)
{
    char a[VST_NAME], b[VST_NAME];
    size_t length = 0;

    for (const char *at = file; *at && *at != '.'; at++)
        if (isalnum((unsigned char)*at) && length < sizeof a - 1) a[length++] = (char)tolower(*at);
    a[length] = 0;

    for (length = 0; *name && length < sizeof b - 1; name++)
        if (isalnum((unsigned char)*name)) b[length++] = (char)tolower(*name);
    b[length] = 0;

    const char *shortName = strlen(a) <= strlen(b) ? a : b;
    const char *longName = strlen(a) <= strlen(b) ? b : a;
    size_t common = strlen(shortName);
    if (!common || strncmp(longName, shortName, common)) return 0;
    if (!longName[common]) return 1;

    static const char *noise[] = {"plugin", "vst", "vsti", "x64", "dll"};
    for (int i = 0; i < 5; i++)
        if (!strcmp(longName + common, noise[i])) return 1;
    return 0;
}

static int find_vst_library(const char *name)
{
    for (int i = 0; i < vstLibraryCount; i++) {
        size_t length = strlen(vstNames[i]);
        if (length > 4 && !_stricmp(vstNames[i] + length - 4, ".dll")) length -= 4;
        if (!_strnicmp(vstNames[i], name, length) && !name[length]) return i;
        if (same_plugin(vstNames[i], name)) return i;
    }
    return -1;
}

static int restore_sound(int number)
{
    open_sounds();
    if (!soundList) return -1;

    while (InterlockedCompareExchange(&soundList->lock, 1, 0)) Sleep(0);

    int count = (int)soundList->count, seed = 0;
    char name[SOUND_NAME];
    int found = number >= 1 && number <= count;
    if (found) {
        memcpy(name, soundList->name[number - 1], SOUND_NAME);
        seed = soundList->seed[number - 1];
    }

    InterlockedExchange(&soundList->lock, 0);
    if (!found) return -1;
    name[SOUND_NAME - 1] = 0;

    log_trace("[%9.3f] restore sound %d '%s' (ASIO %s, plugin %p)\n", vst_log_time(), number, name,
              g.started ? "running" : "stopped", (void *)vstEffect);

    if (strstr(name, " drum samples")) {
        if (!drumCount) {
            log_error("The sound '%s' needs the drum samples, and they are not loaded.\n", name);
            return -1;
        }
        int restart = vstEffect ? g.started : 0;
        if (restart) {
            log_trace("[%9.3f] stopping ASIO for the change\n", vst_log_time());
            g.asio->vtable->stop(g.asio);
            g.started = 0;
        }
        if (vstEffect) suspend_vst_effect();
        seed_drums(seed);
        g.samplesSound = 1;
        assign_drums();
        g.soundNumber = number;
        if (restart) {
            if (g.asio->vtable->start(g.asio) == ASE_OK) {
                log_trace("[%9.3f] ASIO started again\n", vst_log_time());
                g.started = 1;
            } else {
                log_error("ASIOStart failed after restoring a sound.\n");
                InterlockedExchange(&g.quit, 1);
            }
        }
        return 0;
    }

    if (strncmp(name, "VST ", 4)) {
        log_error("The sound '%s' is not one this instance can start.\n", name);
        return -1;
    }
    const char *comma = strstr(name + 4, ", ");
    if (!comma || (size_t)(comma - name - 4) >= VST_NAME) return -1;

    char plugin[VST_NAME];
    size_t length = (size_t)(comma - name - 4);
    memcpy(plugin, name + 4, length);
    plugin[length] = 0;

    int preset = 0, octave = 0;
    const char *field = strstr(name, ", preset ");
    if (field) sscanf(field, ", preset %d", &preset);
    field = strstr(name, ", octave ");
    if (field) sscanf(field, ", octave %d", &octave);
    if (octave < -VST_MAX_OCTAVE) octave = -VST_MAX_OCTAVE;
    else if (octave > VST_MAX_OCTAVE) octave = VST_MAX_OCTAVE;

    int library = find_vst_library(plugin);
    if (library < 0) {
        log_error("The sound '%s' needs a plugin that is not loaded.\n", name);
        return -1;
    }
    if (preset < 1 || preset > vstLibraryPresets[library]) preset = 0;

    log_trace("[%9.3f] restore plugin '%s' library %d, preset %d of %d, octave %+d, instance %p\n",
              vst_log_time(), plugin, library, preset, vstLibraryPresets[library], octave,
              (void *)vstInstances[library]);

    vstProcessedWhileChanging = 0;
    vstChanging = 1;
    int restart = g.started;
    if (restart) {
        log_trace("[%9.3f] stopping ASIO for the change\n", vst_log_time());
        g.asio->vtable->stop(g.asio);
        g.started = 0;
    }
    suspend_vst_effect();
    if (start_vst(library, preset - 1, octave) != 0)
        log_error("Could not start the plugin for the sound '%s'.\n", name);
    else {
        vstOctave = octave;
        g.samplesSound = 0;
        g.soundNumber = number;
    }

    if (restart) {
        if (g.asio->vtable->start(g.asio) == ASE_OK) {
            log_trace("[%9.3f] ASIO started again\n", vst_log_time());
            g.started = 1;
        } else {
            log_error("ASIOStart failed after restoring a sound.\n");
            InterlockedExchange(&g.quit, 1);
        }
    }
    vstChanging = 0;
    if (vstProcessedWhileChanging)
        log_trace("[%9.3f] plugin processed audio during the change\n", vst_log_time());
    return g.soundNumber == number ? 0 : -1;
}

/* Overwrites the meters line in place, so a message leaves no blank line behind it. */
static void console_line(const char *text)
{
    fprintf(consoleOut, "\r%-*s\n", g.lineWidth, text);
    fflush(consoleOut);
    g.lineWidth = 0;
}

static void apply_scale(unsigned mask, int root, const char *name)
{
    char notes[64], line[160];

    scaleMask = mask;
    scale_notes(notes, sizeof notes, root);
    snprintf(line, sizeof line, "  random scale: %s %s (%s)", pitch_name(root), name, notes);
    console_line(line);
    log_trace("random scale: %s %s (%s)\n", pitch_name(root), name, notes);
}

/* A follower takes the session's scale on, and takes it over again whenever it moves. */
static void follow_scale(void)
{
    open_cue();
    if (!scaleFollow || !cue || !cue->scale_mask || cue->scale_seq == scaleSeen) return;

    scaleSeen = cue->scale_seq;
    apply_scale((unsigned)cue->scale_mask, (int)cue->scale_root, cue->scale_name);
}

static void draw_scale(void)
{
    int root = rand() % 12;
    const Scale *scale = &scales[rand() % (int)(sizeof scales / sizeof *scales)];
    unsigned mask = scale_root_mask(scale_mask(scale->pitches), root);

    publish_scale(mask, root, scale->name);
    scaleSeen = cue ? cue->scale_seq : 0;
    apply_scale(mask, root, scale->name);
}

static void print_sound(const char *prefix)
{
    char name[160], line[192];
    sound_name(name, sizeof name);
    if (!name[0]) return;

    if (!g.soundNumber)
        g.soundNumber = sound_number(name, g.samplesSound ? drumSeed : 0);
    remember_sound(g.soundNumber);
    save_song();

    snprintf(line, sizeof line, "  %s%d: %s", prefix, g.soundNumber, name);
    console_line(line);
    log_trace("sound %d: %s\n", g.soundNumber, name);
}

static int take_sound(int number)
{
    log_trace("[%9.3f] taking sound %d\n", vst_log_time(), number);
    if (restore_sound(number) != 0) {
        log_trace("[%9.3f] sound %d did not start\n", vst_log_time(), number);
        return -1;
    }

    print_sound("sound ");
    add_sound_mark(g.soundNumber, (ULONGLONG)audioClock);
    return 0;
}

/* A stems instance that loads a song sets every instrument's last sound, so an
   instance that was already running takes its sound on too. */
static void follow_song_sound(void)
{
    static int failed;

    int number = last_sound_number();
    if (!number || number == g.soundNumber || number == failed) return;
    log_trace("[%9.3f] the song is on sound %d\n", vst_log_time(), number);
    failed = take_sound(number) == 0 ? 0 : number;
}

static void new_sound(void)
{
    int previous = g.soundNumber, previousSamples = g.samplesSound;
    g.soundNumber = 0;
    choose_sound(g.samplesRatio);
    if (g.samplesSound) {
        seed_drums(0);
        assign_drums();
    } else if (!vstLibraryCount || !vst_sound_available()) {
        if (vstLibraryCount) log_error("Every VST sound the song does not already have is used up.\n");
        g.soundNumber = previous;
        g.samplesSound = previousSamples;
        return;
    } else new_vst_sound();

    print_sound("new sound ");
    add_sound_mark(g.soundNumber, (ULONGLONG)audioClock);
}

/* A sound of the kind this instance never draws itself, so a step lands past it: at a
   samples_ratio of 100 the drums never fall on a VST preset, at 0 a VST never falls on
   the drums. Anything between the two draws both, so nothing is skipped. */
static int other_kind(int mode)
{
    if (g.samplesRatio >= 100 && drumCount && mode == MODE_SYNTH) return 1;
    if (g.samplesRatio <= 0 && vstLibraryCount && mode == MODE_SAMPLES) return 1;
    return 0;
}

static const char *mode_name(int mode)
{
    return mode == MODE_SAMPLES ? "the drums" : mode == MODE_SYNTH ? "a VST preset" : "an audio take";
}

/* The nearest sound in the direction of the step that this instance draws, if any. */
static int near_sound(int number, int step, int count)
{
    while (number >= 1 && number <= count) {
        int mode = sound_mode(number);
        if (!other_kind(mode)) return number;
        log_trace("[%9.3f] stepping past sound %d, %s\n", vst_log_time(), number, mode_name(mode));
        number += step;
    }
    return 0;
}

/* The console's clicks walk the shared sounds, and a click past the highest draws a new one. */
static void step_sound(int step)
{
    int count = soundList ? (int)soundList->count : 0;
    log_trace("[%9.3f] step %+d from sound %d of %d\n", vst_log_time(), step, g.soundNumber, count);

    if (step > 0 && g.soundNumber >= 1 && g.soundNumber < count) {
        int number = near_sound(g.soundNumber + 1, 1, count);
        if (number) take_sound(number);
        else {
            log_trace("[%9.3f] nothing past sound %d is drawn here, drawing a new sound\n",
                      vst_log_time(), count);
            new_sound();
        }
    } else if (step < 0 && g.soundNumber > 1) {
        int number = near_sound(g.soundNumber - 1, -1, count);
        if (number) take_sound(number);
        else
            log_trace("[%9.3f] nothing below sound %d is drawn here, staying on it\n", vst_log_time(),
                      g.soundNumber);
    } else if (step > 0) new_sound();
}

static void close_vst(void)
{
    close_vst_effect();
    for (int i = 0; i < vstLibraryCount; i++) {
        FreeLibrary(vstLibraries[i]);
        free(vstTastes[i]);
        vstTastes[i] = NULL;
    }
    vstLibraryCount = 0;
}

/* The Windows master volume, through Core Audio's endpoint volume. The SDK headers are
   C++ only, so only the vtable slots up to GetMasterVolumeLevelScalar are declared. */

static const GUID enumeratorClass = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID enumeratorInterface = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID endpointVolumeInterface = {0x5CDF2C82, 0x841E, 0x4546, {0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A}};

typedef struct {
    void *queryInterface, *addRef;
    ULONG (STDMETHODCALLTYPE *Release)(void *);
    void *enumAudioEndpoints;
    HRESULT (STDMETHODCALLTYPE *GetDefaultAudioEndpoint)(void *, int, int, void **);
} EnumeratorVtbl;

typedef struct {
    void *queryInterface, *addRef;
    ULONG (STDMETHODCALLTYPE *Release)(void *);
    HRESULT (STDMETHODCALLTYPE *Activate)(void *, const GUID *, DWORD, void *, void **);
} DeviceVtbl;

typedef struct {
    void *queryInterface, *addRef;
    ULONG (STDMETHODCALLTYPE *Release)(void *);
    void *registerControlChangeNotify, *unregisterControlChangeNotify, *getChannelCount,
         *setMasterVolumeLevel, *setMasterVolumeLevelScalar, *getMasterVolumeLevel;
    HRESULT (STDMETHODCALLTYPE *GetMasterVolumeLevelScalar)(void *, float *);
} EndpointVolumeVtbl;

static void *deviceEnumerator;

static void open_master_volume(void)
{
    if (FAILED(CoCreateInstance(&enumeratorClass, NULL, CLSCTX_ALL, &enumeratorInterface, &deviceEnumerator)))
        deviceEnumerator = NULL;
}

static float read_master_volume(void)
{
    if (!deviceEnumerator) return 1.0f;

    void *device = NULL, *endpoint = NULL;
    float volume = 1.0f;
    EnumeratorVtbl *enumerator = *(EnumeratorVtbl **)deviceEnumerator;

    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(deviceEnumerator, 0 /* eRender */, 1 /* eMultimedia */, &device)) && device) {
        DeviceVtbl *deviceVtable = *(DeviceVtbl **)device;
        if (SUCCEEDED(deviceVtable->Activate(device, &endpointVolumeInterface, CLSCTX_ALL, NULL, &endpoint)) && endpoint) {
            EndpointVolumeVtbl *volumeVtable = *(EndpointVolumeVtbl **)endpoint;
            if (FAILED(volumeVtable->GetMasterVolumeLevelScalar(endpoint, &volume))) volume = 1.0f;
            volumeVtable->Release(endpoint);
        }
        deviceVtable->Release(device);
    }
    return volume;
}

/* Auto gain brings a sound's loudest sample of the session to 1.0, so it plays back at
   that level whether it came in hot or quiet. Each sound keeps its own peak; nothing is
   written out, so every run starts again from 1.0. */
static float soundPeaks[SOUND_MAX + 1], inputPeak, synthPeak;

/* Anything at or below the noise floor is silence before the gain and the analyzers see
   it, so an idle device is neither lifted nor scored. The gate opens and closes over a
   short attack and release, so a block crossing the floor never steps in level. */
#define GATE_ATTACK 0.001f
#define GATE_RELEASE 0.049f
static float soundGates[SOUND_MAX + 1], inputGate, synthGate;

static void noise_floor(float *samples, int channels, int frames, float *gate)
{
    int open = 0;

    for (int c = 0; c < channels && !open; c++)
        for (int i = 0; i < frames; i++)
            if (fabsf(samples[(size_t)c * frames + i]) > NOISE_FLOOR) { open = 1; break; }

    if (open && *gate >= 1.0f) return;

    float level = *gate;
    float step = 1.0f / (g.rate * (open ? GATE_ATTACK : GATE_RELEASE));
    for (int i = 0; i < frames; i++) {
        level = open ? fminf(level + step, 1.0f) : fmaxf(level - step, 0.0f);
        for (int c = 0; c < channels; c++) samples[(size_t)c * frames + i] *= level;
    }
    *gate = level;
}

static void auto_gain(float *samples, int channels, int frames, float *peak)
{
    float highest = *peak;

    for (int c = 0; c < channels; c++) {
        const float *channel = samples + (size_t)c * frames;
        for (int i = 0; i < frames; i++) {
            float value = fabsf(channel[i]);
            if (value > NOISE_FLOOR && value > highest) highest = value;
        }
    }
    *peak = highest;
    if (highest <= 0.0f) return;

    float gain = 1.0f / highest;
    for (int c = 0; c < channels; c++) {
        float *channel = samples + (size_t)c * frames;
        for (int i = 0; i < frames; i++) channel[i] *= gain;
    }
}

/* The master limiter turns the whole output down on any frame that crosses full scale,
   by the one gain its loudest channel needs, so the channels keep their balance. The
   attack is that frame, so the master never clips; the gain returns over LIMIT_RELEASE. */
#define LIMIT_RELEASE 0.05f
static float limitGain = 1.0f;

static void limit_master(float *mix, int frames)
{
    const float recover = 1.0f / (float)(g.rate * LIMIT_RELEASE);

    for (int i = 0; i < frames; i++) {
        float needed = 1.0f;
        for (int j = 0; j < g.nOut; j++) {
            float magnitude = fabsf(mix[(size_t)j * frames + i]);
            if (magnitude > 1.0f && 1.0f / magnitude < needed) needed = 1.0f / magnitude;
        }
        limitGain = needed < limitGain ? needed : fminf(limitGain + recover, needed);
        for (int j = 0; j < g.nOut; j++) mix[(size_t)j * frames + i] *= limitGain;
    }
}

static void process_buffer(int32_t index)
{
    const int frames = (int)g.bufferSize;
    const float volume = g.volume;

    check_loop_cue();
    take_buffer(frames);

    for (int c = 0; c < g.nIn; c++)
        sample_to_float(g.bufferInfo[c].buffers[index], g.inFormat[c], g.inputFloats + (size_t)c * frames, frames);
    noise_floor(g.inputFloats, g.nIn, frames, &inputGate);

    for (int c = 0; c < g.nIn; c++) {
        const float *samples = g.inputFloats + (size_t)c * frames;
        float peak = 0.0f;
        for (int i = 0; i < frames; i++) {
            float value = fabsf(samples[i]);
            if (value > peak) peak = value;
        }
        float held = g.peak[c] * 0.97f;
        g.peak[c] = peak > held ? peak : held;
    }
    auto_gain(g.inputFloats, g.nIn, frames, &inputPeak);

    memset(g.synthFloats, 0, (size_t)frames * sizeof(float));
    if (g.synthEnabled || instrumentMode) drain_midi();
    if (g.synthEnabled) {
        synth_render(g.synthFloats, frames);
        noise_floor(g.synthFloats, 1, frames, &synthGate);
        auto_gain(g.synthFloats, 1, frames, &synthPeak);
    }

    if (playlistMode) render_playlist(g.fileFloats, g.nOut, frames);
    else if (instrumentMode) {
        render_instruments(g.fileFloats, g.nOut, frames);
        noise_floor(g.fileFloats, g.nOut, frames, &soundGates[g.soundNumber]);
        auto_gain(g.fileFloats, g.nOut, frames, &soundPeaks[g.soundNumber]);
        taste_tick(frames);
    }

    for (int j = 0; j < g.nOut; j++) {
        int source = g.nIn ? j % g.nIn : -1;
        const float *input = source >= 0 ? g.inputFloats + (size_t)source * frames : NULL;
        const float *music = g.fileFloats ? g.fileFloats + (size_t)j * frames : NULL;
        float *mix = g.mixFloats + (size_t)j * frames;

        for (int i = 0; i < frames; i++) {
            float value = (input ? input[i] : 0.0f) + g.synthFloats[i];
            if (music) value += music[i];
            mix[i] = value * volume;
        }
        if (take.active) take_mix(mix, frames);
        if (j == 0) {
            rating_audio(mix, frames);
            if (recording.active) recording_audio(mix, frames);
        }
    }

    /* The limiter is the last thing before the outputs, so the take, the rating and the
       recording keep the unlimited sum and only the monitor is held at full scale. */
    limit_master(g.mixFloats, frames);

    for (int j = 0; j < g.nOut; j++) {
        void *output = g.bufferInfo[g.nIn + j].buffers[index];
        sample_from_float(g.mixFloats + (size_t)j * frames, output, g.outFormat[j], frames);
    }

    if (take.active) {
        take.last->frames += (size_t)frames;
        take.frames += (drwav_uint64)frames;
    }
    audioFrames += (ULONGLONG)frames;
    audioClock = (LONGLONG)audioFrames;
}

static void on_buffer_switch(int32_t index, ASIOBool directProcess)
{
    (void)directProcess;
    process_buffer(index);
    if (g.postOutput) g.asio->vtable->outputReady(g.asio);
}

static ASIOTime *on_buffer_switch_time_info(ASIOTime *params, int32_t index, ASIOBool directProcess)
{
    (void)directProcess;
    process_buffer(index);
    if (g.postOutput) g.asio->vtable->outputReady(g.asio);
    return params;
}

static void on_sample_rate_changed(ASIOSampleRate rate)
{
    if (rate > 0) InterlockedExchange(&g.reset, 1);
}

static int32_t on_asio_message(int32_t selector, int32_t value, void *message, double *opt)
{
    (void)message;
    (void)opt;

    switch (selector) {
    case kAsioSelectorSupported:
        return value == kAsioEngineVersion || value == kAsioResetRequest ||
               value == kAsioBufferSizeChange || value == kAsioResyncRequest ||
               value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo ||
               value == kAsioSupportsTimeCode;
    case kAsioEngineVersion:
        return 2;
    case kAsioResetRequest:
    case kAsioBufferSizeChange:
        InterlockedExchange(&g.reset, 1);
        return 1;
    case kAsioResyncRequest:
    case kAsioLatenciesChanged:
        return 1;
    case kAsioSupportsTimeInfo:
        return 1;
    case kAsioSupportsTimeCode:
        return 0;
    default:
        return 0;
    }
}

static void CALLBACK midi_in_proc(HMIDIIN handle, UINT message, DWORD_PTR instance,
                                  DWORD_PTR param1, DWORD_PTR param2)
{
    (void)handle;
    (void)instance;
    (void)param2;

    if (message != MIM_DATA) return;

    uint32_t data = (uint32_t)param1;
    int channel = (int)(data & 0x0f) + 1;
    if (g.midiChannel && channel != g.midiChannel) return;

    follow_scale();
    int status = (int)(data & 0xf0);
    if (status == 0xe0 && !g.pitchBend) return;
    if (scaleMask && (status == 0x80 || status == 0x90 || status == 0xa0))
        data = (data & 0xffff00ffu) | (uint32_t)scale_note((int)(data >> 8) & 0x7f) << 8;

    if (g.midiStream)
        log_line("MIDI ch %d  %02X %02X %02X", channel, (int)(data & 0xff),
                 (int)(data >> 8) & 0x7f, (int)(data >> 16) & 0x7f);
    if (g.midiOut) midiOutShortMsg(g.midiOut, data);
    midi_push(data);
}

static HANDLE quitEvent;

static BOOL WINAPI ctrl_handler(DWORD type)
{
    InterlockedExchange(&g.quit, 1);
    log_trace("shutdown: console event %lu\n", (unsigned long)type);
    if (quitEvent && (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT)) {
        /* Windows ends the process itself once its own timeout is up, whatever the handler
           does, so the wait spends that whole budget on the report rather than a fixed
           slice of it. */
        UINT timeout = 5000;

        if (!SystemParametersInfoW(SPI_GETHUNGAPPTIMEOUT, 0, &timeout, 0) || timeout < 2000)
            timeout = 5000;
        log_trace("shutdown: waiting up to %lu ms for exit\n", (unsigned long)timeout - 1000);
        DWORD waited = WaitForSingleObject(quitEvent, (DWORD)timeout - 1000);
        log_trace("shutdown: wait %s\n", waited == WAIT_OBJECT_0 ? "finished" : "timed out");
    }
    return TRUE;
}

static HHOOK keyHook;
static int pendingStep;

/* A hook sees the keys a keyboard presses and the ones another program sends, which raw
   input never reports, and leaves the key to reach whatever window has the focus. */
static LRESULT CALLBACK key_proc(int code, WPARAM wparam, LPARAM lparam)
{
    static int heldTab, held1;

    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT *key = (const KBDLLHOOKSTRUCT *)lparam;
        int *held = key->vkCode == VK_TAB ? &heldTab : key->vkCode == '1' ? &held1 : NULL;
        const char *name = key->vkCode == VK_TAB ? "Tab" : "1";

        if (held && (wparam == WM_KEYUP || wparam == WM_SYSKEYUP)) {
            *held = 0;
            log_trace("[%9.3f] hotkey %s up\n", vst_log_time(), name);
        } else if (held && !*held) {
            *held = 1;
            pendingStep = key->vkCode == VK_TAB ? 1 : -1;
            log_trace("[%9.3f] hotkey %s down, step %+d queued\n", vst_log_time(), name, pendingStep);
        } else if (held) {
            log_trace("[%9.3f] hotkey %s down, still held, step ignored\n", vst_log_time(), name);
        }
    }
    return CallNextHookEx(NULL, code, wparam, lparam);
}

static LRESULT CALLBACK wnd_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    return DefWindowProcA(window, message, wparam, lparam);
}

static HWND create_window(HINSTANCE instance)
{
    WNDCLASSA windowClass;
    memset(&windowClass, 0, sizeof windowClass);
    windowClass.lpfnWndProc = wnd_proc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = "RestlessVirtuosoWindow";
    RegisterClassA(&windowClass);
    return CreateWindowExA(0, windowClass.lpszClassName, "restless_virtuoso", 0, 0, 0, 0, 0,
                           NULL, NULL, instance, NULL);
}

typedef struct {
    HWND window;
    RECT rect;
} ConsoleWindow;

typedef struct {
    HWND self;
    int seen, count;
    ConsoleWindow others[64];
} ConsoleWindows;

static int instance_console_title(const wchar_t *title)
{
    return !_wcsicmp(title, L"restless_virtuoso") ||
           !_wcsicmp(title, L"restless_virtuoso crucible");
}

static BOOL CALLBACK find_console_windows(HWND window, LPARAM param)
{
    ConsoleWindows *found = (ConsoleWindows *)param;
    wchar_t title[64] = L"", cls[64] = L"";
    found->seen++;
    if (window == found->self) return TRUE;
    GetClassNameW(window, cls, 64);
    int console = !_wcsicmp(cls, L"ConsoleWindowClass");
    int visible = IsWindowVisible(window), iconic = IsIconic(window);
    if (!GetWindowTextW(window, title, 64)) return TRUE;
    if (console || instance_console_title(title))
        log_trace("window %p class %ls title \"%ls\" visible %d iconic %d\n", (void *)window, cls,
                  title, visible, iconic);
    if (!console || !visible || !instance_console_title(title) ||
        found->count == 64) return TRUE;
    RECT rect;
    WINDOWPLACEMENT placement;

    placement.length = sizeof placement;
    if (iconic) {
        if (!GetWindowPlacement(window, &placement)) return TRUE;
        rect = placement.rcNormalPosition;
    } else if (!GetWindowRect(window, &rect)) return TRUE;
    log_trace("instance %p at %ld,%ld to %ld,%ld\n", (void *)window, rect.left, rect.top,
              rect.right, rect.bottom);
    found->others[found->count].window = window;
    found->others[found->count].rect = rect;
    found->count++;
    return TRUE;
}

static int compare_console_windows(const void *a, const void *b)
{
    const RECT *r = &((const ConsoleWindow *)a)->rect;
    const RECT *s = &((const ConsoleWindow *)b)->rect;
    if (r->top != s->top) return r->top < s->top ? -1 : 1;
    return r->left < s->left ? -1 : r->left > s->left;
}

static void place_console_window(void)
{
    HWND window = GetConsoleWindow();
    RECT work;
    DWORD processes[2], count;
    if (!window) { log_trace("console placement: no console window\n"); return; }
    count = GetConsoleProcessList(processes, 2);
    log_trace("console placement: %lu process(es) on console\n", count);
    if (count != 1) { log_trace("console placement: shared console, skipped\n"); return; }
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        log_trace("console placement: work area failed, error %lu\n", GetLastError());
        return;
    }

    ConsoleWindows others;
    memset(&others, 0, sizeof others);
    others.self = window;
    EnumWindows(find_console_windows, (LPARAM)&others);
    int total = others.count + 1;
    log_trace("console placement: %d top-level windows, %d other instance(s)\n", others.seen,
              others.count);

    int columns = 2, rows = 2;
    if (total > 4) {
        columns = 1;
        while (columns * columns < total) columns++;
        rows = (total + columns - 1) / columns;
    }
    int cellW = (work.right - work.left) / columns, cellH = (work.bottom - work.top) / rows;
    if (cellW < 1 || cellH < 1) { log_trace("console placement: no room\n"); return; }

    if (total <= 4) {
        for (int slot = 0; slot < 4; slot++) {
            int left = work.left + slot % 2 * cellW, top = work.top + slot / 2 * cellH;
            int clear = 1;
            for (int i = 0; i < others.count && clear; i++) {
                const RECT *other = &others.others[i].rect;
                clear = left >= other->right || left + cellW <= other->left ||
                        top >= other->bottom || top + cellH <= other->top;
            }
            if (!clear) continue;
            log_trace("console placement: %d,%d, size %dx%d\n", left, top, cellW, cellH);
            SetWindowPos(window, NULL, left, top, cellW, cellH, SWP_NOZORDER | SWP_NOACTIVATE);
            return;
        }
        log_trace("console placement: no free spot\n");
        return;
    }

    qsort(others.others, (size_t)others.count, sizeof others.others[0], compare_console_windows);
    log_trace("console placement: %d instances in a %dx%d grid, cell %dx%d\n", total, columns,
              rows, cellW, cellH);
    for (int i = 0; i < total; i++) {
        int left = work.left + i % columns * cellW, top = work.top + i / columns * cellH;
        SetWindowPos(i < others.count ? others.others[i].window : window, NULL, left, top, cellW,
                     cellH, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static void pump_messages(void)
{
    MSG message;
    while (PeekMessageA(&message, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageA(&message);
    }
    idle_vst_editor();
}

static int list_drivers(char names[][128], int max)
{
    HKEY root;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO", 0, KEY_READ | KEY_WOW64_64KEY, &root) != ERROR_SUCCESS)
        return 0;

    int count = 0;
    for (DWORD index = 0; count < max; index++) {
        char name[128];
        DWORD length = sizeof name;
        if (RegEnumKeyExA(root, index, name, &length, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;

        length = (DWORD)strlen(name);
        if (length > sizeof names[count] - 1) length = sizeof names[count] - 1;
        memcpy(names[count], name, length);
        names[count][length] = 0;
        count++;
    }

    RegCloseKey(root);
    return count;
}

static int driver_clsid(const char *name, CLSID *clsid)
{
    char path[512];
    snprintf(path, sizeof path, "SOFTWARE\\ASIO\\%s", name);

    HKEY key;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
        return -1;

    char text[128] = {0};
    DWORD size = sizeof text - 1;
    DWORD type = 0;
    LONG result = RegQueryValueExA(key, "CLSID", NULL, &type, (LPBYTE)text, &size);
    RegCloseKey(key);
    if (result != ERROR_SUCCESS || type != REG_SZ) return -1;

    wchar_t wide[128];
    if (!MultiByteToWideChar(CP_ACP, 0, text, -1, wide, 128)) return -1;
    return SUCCEEDED(CLSIDFromString(wide, clsid)) ? 0 : -1;
}

static const char *resolve_driver(const char *argument, char names[][128], int count)
{
    if (count == 0) return NULL;
    if (!argument) return names[0];

    char *end;
    long index = strtol(argument, &end, 10);
    if (*argument && !*end) return index >= 0 && index < count ? names[index] : NULL;

    for (int i = 0; i < count; i++)
        if (!_stricmp(names[i], argument)) return names[i];
    return NULL;
}

static int open_driver(const char *name, HWND window)
{
    CLSID clsid;
    if (driver_clsid(name, &clsid) != 0) {
        log_error("ASIO driver '%s' is not registered.\n", name);
        return -1;
    }

    log_trace("creating driver object\n");
    HRESULT result = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &clsid, (void **)&g.asio);
    if (FAILED(result) || !g.asio) {
        log_error("Could not create the ASIO driver object (0x%08lx).\n", (unsigned long)result);
        g.asio = NULL;
        return -1;
    }
    log_trace("driver object 0x%08lx\n", (unsigned long)result);

    log_trace("initializing driver\n");
    HANDLE watchdog = errorLog ? CreateThread(NULL, 0, init_watchdog, NULL, 0, NULL) : NULL;
    ASIOBool initialized = g.asio->vtable->init(g.asio, window);
    InterlockedExchange(&initReturned, 1);
    if (watchdog) CloseHandle(watchdog);
    log_trace("init returned %d\n", initialized);
    if (!initialized) {
        char error[124] = {0};
        g.asio->vtable->getErrorMessage(g.asio, error);
        error[123] = 0;
        log_error("ASIOInit failed: %s\n", error[0] ? error : "no error message from the driver");
        g.asio->vtable->Release(g.asio);
        g.asio = NULL;
        return -1;
    }

    g.asio->vtable->getDriverName(g.asio, g.driverName);
    g.driverName[63] = 0;
    log_trace("driver name '%s'\n", g.driverName);

    log_trace("querying channels\n");
    ASIOError channels = g.asio->vtable->getChannels(g.asio, &g.inCount, &g.outCount);
    log_trace("channels %s, in %d out %d\n", asio_error_text(channels), g.inCount, g.outCount);
    if (channels != ASE_OK) {
        log_error("ASIOGetChannels failed.\n");
        return -1;
    }

    g.postOutput = g.asio->vtable->outputReady(g.asio) == ASE_OK;
    return 0;
}

static int select_channels(const char *spec, int available, int *channels, int *count,
                           int defaultCount, const char *what)
{
    if (spec && !_stricmp(spec, "none")) {
        *count = 0;
        return 0;
    }

    if (!spec) {
        *count = available < defaultCount ? available : defaultCount;
        for (int i = 0; i < *count; i++) channels[i] = i;
        return 0;
    }

    int parsed = parse_channels(spec, available, channels, MAX_SELECTED);
    if (parsed < 0) {
        log_error("Invalid %s channel list '%s' (the driver has %d).\n", what, spec, available);
        return -1;
    }
    *count = parsed;
    return 0;
}

static int setup_rate(int requested)
{
    if (requested > 0) {
        if (g.asio->vtable->canSampleRate(g.asio, (ASIOSampleRate)requested) != ASE_OK) {
            log_error("The driver does not support %d Hz.\n", requested);
            return -1;
        }
        ASIOError error = g.asio->vtable->setSampleRate(g.asio, (ASIOSampleRate)requested);
        if (error != ASE_OK) {
            log_error("ASIOSetSampleRate failed (%s).\n", asio_error_text(error));
            return -1;
        }
    }

    ASIOSampleRate rate = 0;
    g.asio->vtable->getSampleRate(g.asio, &rate);
    if (rate <= 0) rate = requested > 0 ? requested : 48000;
    g.rate = rate;
    synth_set_rate((int)rate);
    return 0;
}

static int setup_buffer(int requested)
{
    int32_t minimum = 0, maximum = 0, preferred = 0, granularity = 0;
    ASIOError error = g.asio->vtable->getBufferSize(g.asio, &minimum, &maximum, &preferred, &granularity);
    if (error != ASE_OK) {
        log_error("ASIOGetBufferSize failed (%s).\n", asio_error_text(error));
        return -1;
    }

    int32_t size = preferred;
    if (requested > 0) {
        if (granularity <= 0) {
            size = requested == preferred || requested == minimum || requested == maximum ? requested : preferred;
        } else {
            size = minimum + ((requested - minimum + granularity / 2) / granularity) * granularity;
            if (size < minimum) size = minimum;
            if (size > maximum) size = maximum;
        }
        if (size != requested)
            log_line("note: buffer size %d is not available, using %d frames", requested, size);
    }

    g.bufferSize = size;
    return 0;
}

static SampleFormat channel_format(int channel, ASIOBool isInput)
{
    ASIOChannelInfo info;
    memset(&info, 0, sizeof info);
    info.channel = channel;
    info.isInput = isInput;

    if (g.asio->vtable->getChannelInfo(g.asio, &info) != ASE_OK) {
        log_error("ASIOGetChannelInfo failed for %s %d.\n", isInput ? "input" : "output", channel + 1);
        return SAMPLE_UNSUPPORTED;
    }

    SampleFormat format = sample_format_from_asio(info.type);
    if (format == SAMPLE_UNSUPPORTED)
        log_error("%s %d uses an unsupported sample format (%s).\n",
                isInput ? "Input" : "Output", channel + 1, sample_format_name(info.type));
    return format;
}

static void free_buffers(void)
{
    free(g.inputFloats);
    free(g.fileFloats);
    free(g.synthFloats);
    free(g.mixFloats);
    g.inputFloats = g.fileFloats = g.synthFloats = g.mixFloats = NULL;
}

static int create_buffers(void)
{
    for (int c = 0; c < g.nIn; c++) {
        g.inFormat[c] = channel_format(g.inCh[c], ASIOTrue);
        if (g.inFormat[c] == SAMPLE_UNSUPPORTED) return -1;
    }
    for (int j = 0; j < g.nOut; j++) {
        g.outFormat[j] = channel_format(g.outCh[j], ASIOFalse);
        if (g.outFormat[j] == SAMPLE_UNSUPPORTED) return -1;
    }

    size_t frames = (size_t)g.bufferSize;
    free_buffers();
    g.inputFloats = g.nIn ? malloc(frames * g.nIn * sizeof(float)) : NULL;
    g.fileFloats = (playlistMode || instrumentMode) ? malloc(frames * g.nOut * sizeof(float)) : NULL;
    g.synthFloats = malloc(frames * sizeof(float));
    g.mixFloats = malloc(frames * (g.nOut ? g.nOut : 1) * sizeof(float));
    if ((g.nIn && !g.inputFloats) || ((playlistMode || instrumentMode) && !g.fileFloats) ||
        !g.synthFloats || !g.mixFloats) {
        log_error("Out of memory for %d-frame buffers.\n", g.bufferSize);
        free_buffers();
        return -1;
    }

    memset(g.bufferInfo, 0, sizeof g.bufferInfo);
    for (int c = 0; c < g.nIn; c++) {
        g.bufferInfo[c].isInput = ASIOTrue;
        g.bufferInfo[c].channelNum = g.inCh[c];
    }
    for (int j = 0; j < g.nOut; j++) {
        g.bufferInfo[g.nIn + j].isInput = ASIOFalse;
        g.bufferInfo[g.nIn + j].channelNum = g.outCh[j];
    }

    ASIOError error = g.asio->vtable->createBuffers(g.asio, g.bufferInfo, g.nIn + g.nOut,
                                            g.bufferSize, &callbacks);
    if (error != ASE_OK) {
        log_error("ASIOCreateBuffers failed (%s).\n", asio_error_text(error));
        free_buffers();
        return -1;
    }
    g.buffersCreated = 1;

    int32_t latencyIn = 0, latencyOut = 0;
    g.asio->vtable->getLatencies(g.asio, &latencyIn, &latencyOut);
    g.latencyIn = latencyIn;
    g.latencyOut = latencyOut;
    return 0;
}

static const char *midi_error_text(MMRESULT result)
{
    static char text[256];
    if (midiInGetErrorTextA(result, text, sizeof text) == MMSYSERR_NOERROR) return text;

    switch (result) {
    case MMSYSERR_ALLOCATED: return "the device is already in use";
    case MMSYSERR_BADDEVICEID: return "invalid device index";
    case MMSYSERR_NODRIVER: return "the device driver is not installed";
    case MMSYSERR_NOTENABLED: return "the device driver is disabled";
    case MMSYSERR_INVALPARAM: return "invalid parameter";
    default: return "unknown MIDI error";
    }
}

static const char *midi_error_hint(MMRESULT result)
{
    switch (result) {
    case MMSYSERR_ALLOCATED: return "another program is using the device; close it and retry";
    case MMSYSERR_NODRIVER: return "the driver failed to load; reconnect the device or restart Windows";
    case MMSYSERR_NOTENABLED: return "the driver is disabled in Device Manager";
    case MMSYSERR_BADDEVICEID: return "the device index is out of date; the device list changed";
    case MMSYSERR_INVALPARAM: return "the device vanished after it was listed; reconnect it";
    case MMSYSERR_NOMEM: return "the port could not be allocated; another program may hold it, or the device is stuck";
    case MMSYSERR_NOTSUPPORTED: return "the driver rejects this open mode";
    default: return "the code above is the only detail Windows reports";
    }
}

static const char *midi_in_label(int index, char *label, size_t size)
{
    MIDIINCAPS caps;
    label[0] = 0;
    if (midiInGetDevCaps((UINT)index, &caps, sizeof caps) == MMSYSERR_NOERROR)
        snprintf(label, size, " (%s)", caps.szPname);
    return label;
}

static void diagnose_midi_input(int index, MMRESULT failure)
{
    UINT count = midiInGetNumDevs();
    log_error("  %u MIDI inputs are listed now\n", count);

    if ((UINT)index >= count)
        log_error("  input %d is no longer listed; it was removed after the device list was read\n", index);
    else {
        MIDIINCAPS caps;
        if (midiInGetDevCaps((UINT)index, &caps, sizeof caps) != MMSYSERR_NOERROR)
            log_error("  input %d no longer reports any details\n", index);
        else
            log_error("  input %d is '%s', driver %u.%u, manufacturer 0x%04x, product 0x%04x\n",
                      index, caps.szPname, (unsigned)(caps.vDriverVersion >> 8),
                      (unsigned)(caps.vDriverVersion & 0xff), (unsigned)caps.wMid, (unsigned)caps.wPid);
    }

    if (failure == MMSYSERR_NODRIVER || failure == MMSYSERR_NOTENABLED) return;
    if ((UINT)index >= count) return;

    HMIDIIN probe = NULL;
    MMRESULT result = midiInOpen(&probe, (UINT)index, 0, 0, CALLBACK_NULL);
    if (result == MMSYSERR_NOERROR) {
        midiInClose(probe);
        log_error("  it opens without a callback, so the driver is rejecting callback mode\n");
    } else
        log_error("  it also fails to open without a callback: %s (error %u)\n",
                  midi_error_text(result), (unsigned)result);
}

static int resolve_midi_in(const char *argument)
{
    UINT count = midiInGetNumDevs();
    char *end;
    long index = strtol(argument, &end, 10);
    if (*argument && !*end) return index >= 0 && index < (long)count ? (int)index : -1;

    for (UINT i = 0; i < count; i++) {
        MIDIINCAPS caps;
        if (midiInGetDevCaps(i, &caps, sizeof caps) == MMSYSERR_NOERROR && !_stricmp(caps.szPname, argument))
            return (int)i;
    }
    return -1;
}

static int resolve_midi_out(const char *argument)
{
    UINT count = midiOutGetNumDevs();
    char *end;
    long index = strtol(argument, &end, 10);
    if (*argument && !*end) return index >= 0 && index < (long)count ? (int)index : -1;

    for (UINT i = 0; i < count; i++) {
        MIDIOUTCAPS caps;
        if (midiOutGetDevCaps(i, &caps, sizeof caps) == MMSYSERR_NOERROR && !_stricmp(caps.szPname, argument))
            return (int)i;
    }
    return -1;
}

static int open_midi_input(const char *spec)
{
    int index = resolve_midi_in(spec);
    if (index < 0) {
        log_error("MIDI input '%s' not found (use --list).\n", spec);
        return -1;
    }

    char label[128];
    midi_in_label(index, label, sizeof label);

    MMRESULT result = MMSYSERR_NOERROR;
    for (int attempt = 1; attempt <= 3; attempt++) {
        g.midiIn = NULL;
        result = midiInOpen(&g.midiIn, (UINT)index, (DWORD_PTR)midi_in_proc, 0, CALLBACK_FUNCTION);
        if (result == MMSYSERR_NOERROR) break;
        log_error("MIDI input %d%s failed to open on attempt %d: %s (error %u).\n",
                  index, label, attempt, midi_error_text(result), (unsigned)result);
        Sleep(250);
    }
    if (result != MMSYSERR_NOERROR) {
        log_error("  likely cause: %s\n", midi_error_hint(result));
        diagnose_midi_input(index, result);
        return -1;
    }

    result = midiInStart(g.midiIn);
    if (result != MMSYSERR_NOERROR) {
        log_error("MIDI input %d%s opened but failed to start: %s (error %u).\n",
                  index, label, midi_error_text(result), (unsigned)result);
        log_error("  likely cause: %s\n", midi_error_hint(result));
        midiInClose(g.midiIn);
        g.midiIn = NULL;
        return -1;
    }
    g.midiInIndex = index;
    return 0;
}

static int open_midi_output(const char *spec)
{
    int index = resolve_midi_out(spec);
    if (index < 0) {
        log_error("MIDI output '%s' not found (use --list).\n", spec);
        return -1;
    }

    MIDIOUTCAPS caps;
    char label[128] = "";
    if (midiOutGetDevCaps((UINT)index, &caps, sizeof caps) == MMSYSERR_NOERROR)
        snprintf(label, sizeof label, " (%s)", caps.szPname);

    MMRESULT result = midiOutOpen(&g.midiOut, (UINT)index, 0, 0, CALLBACK_NULL);
    if (result != MMSYSERR_NOERROR) {
        log_error("Could not open MIDI output %d%s: %s (error %u).\n",
                  index, label, midi_error_text(result), (unsigned)result);
        log_error("  likely cause: %s\n", midi_error_hint(result));
        return -1;
    }
    g.midiOutIndex = index;
    return 0;
}

static void list_devices(void)
{
    char names[64][128];
    int drivers = list_drivers(names, 64);

    fprintf(consoleOut, "ASIO drivers:\n");
    for (int i = 0; i < drivers; i++) fprintf(consoleOut, "  %d  %s\n", i, names[i]);
    if (!drivers) fprintf(consoleOut, "  (none)\n");

    fprintf(consoleOut, "MIDI inputs:\n");
    UINT inputs = midiInGetNumDevs();
    for (UINT i = 0; i < inputs; i++) {
        MIDIINCAPS caps;
        MMRESULT result = midiInGetDevCaps(i, &caps, sizeof caps);
        if (result == MMSYSERR_NOERROR) fprintf(consoleOut, "  %u  %s\n", i, caps.szPname);
        else fprintf(consoleOut, "  %u  (no details: %s)\n", i, midi_error_text(result));
    }
    if (!inputs) fprintf(consoleOut, "  (none)\n");
}

static HANDLE consoleInput;
static DWORD consoleMode;
static int consoleModeSet;

static void init_console_input(void)
{
    consoleInput = GetStdHandle(STD_INPUT_HANDLE);
    if (consoleInput == INVALID_HANDLE_VALUE || !GetConsoleMode(consoleInput, &consoleMode)) {
        consoleInput = NULL;
        return;
    }
    consoleModeSet = SetConsoleMode(consoleInput,
        ENABLE_EXTENDED_FLAGS | ENABLE_MOUSE_INPUT | ENABLE_PROCESSED_INPUT);
}

static void read_console_input(void)
{
    if (!consoleInput) return;

    DWORD available = 0;
    while (GetNumberOfConsoleInputEvents(consoleInput, &available) && available) {
        INPUT_RECORD records[8];
        DWORD read = 0, wanted = available < 8 ? available : 8;
        if (!ReadConsoleInputA(consoleInput, records, wanted, &read) || !read) return;

        for (DWORD i = 0; i < read; i++) {
            if (records[i].EventType == KEY_EVENT) {
                KEY_EVENT_RECORD *key = &records[i].Event.KeyEvent;
                if (key->bKeyDown && key->wVirtualKeyCode == 'G' &&
                    (key->dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)))
                    vstEditorRequested = 1;
                continue;
            }
            if (records[i].EventType != MOUSE_EVENT || !instrumentMode) continue;
            MOUSE_EVENT_RECORD *mouse = &records[i].Event.MouseEvent;
            if (mouse->dwEventFlags) continue;
            if (mouse->dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) step_sound(1);
            else if (mouse->dwButtonState & RIGHTMOST_BUTTON_PRESSED) step_sound(-1);
        }
    }
}

static void draw_meters(void)
{
    char line[512];
    int length = 0;
    line[0] = 0;
    int shown = g.nIn < MAX_METERS ? g.nIn : MAX_METERS;

    for (int c = 0; c < shown; c++) {
        float peak = g.peak[c];
        float db = peak > 0.000001f ? 20.0f * log10f(peak) : -60.0f;
        int bars = (int)((db + 60.0f) / 6.0f);
        if (bars < 0) bars = 0;
        if (bars > 10) bars = 10;

        char bar[11];
        memset(bar, '-', 10);
        bar[10] = 0;
        memset(bar, '#', (size_t)bars);

        length += snprintf(line + length, sizeof line - (size_t)length, "%2d [%s] %6.1f  ", g.inCh[c] + 1, bar, db);
        if (length > (int)sizeof line - 1) length = (int)sizeof line - 1;
    }

    if (g.nIn > shown && length < (int)sizeof line - 4)
        length += snprintf(line + length, sizeof line - (size_t)length, "...");

    if (length > (int)sizeof line - 1) length = (int)sizeof line - 1;

    if (playlistMode) {
        double position = playlistElapsed, total = loop_length();
        static int overrun;

        if (position > loop_length() + 0.05) {
            if (!overrun) log_playlist("past the pass's length", position);
            overrun = 1;
        } else overrun = 0;

        int filled = total > 0.0 ? (int)(position / total * 24.0) : 0;
        if (filled > 24) filled = 24;

        char bar[25];
        memset(bar, '-', 24);
        memset(bar, '=', (size_t)filled);
        bar[24] = 0;

        int played = (int)(position + 0.5), pass = (int)(total + 0.5);
        length += snprintf(line + length, sizeof line - (size_t)length, "%s[%s] %d:%02d/%d:%02d",
                           length ? "  " : "", bar, played / 60, played % 60, pass / 60, pass % 60);
        if (length > (int)sizeof line - 1) length = (int)sizeof line - 1;
    }

    double segment, rating;
    int taking;

    EnterCriticalSection(&ratingModuleLock);
    segment = ratingSegment;
    rating = ratingValue;
    taking = instrumentMode && ratingOwnPattern.active;
    LeaveCriticalSection(&ratingModuleLock);

    length += snprintf(line + length, sizeof line - (size_t)length, "%ssegment %.0f ms  rating %.6f%s",
                       length ? "  " : "", segment, rating, taking ? " O" : "");
    if (length > (int)sizeof line - 1) length = (int)sizeof line - 1;
    if (length < g.lineWidth) {
        memset(line + length, ' ', (size_t)(g.lineWidth - length));
        length = g.lineWidth;
        line[length] = 0;
    }
    g.lineWidth = length;

    fprintf(consoleOut, "\r%s", line);
    fflush(consoleOut);
}

/* An instrument jamming into this group is asked to stop and write its take while
   the cue still names the folder, so closing the group does not discard it. */
static void finish_takes(void)
{
    if (!cue || cue->pid != GetCurrentProcessId()) return;

    cue->closing = 1;
    for (int i = 0; i < 5000 && cue->recording > 0; i++) Sleep(1);
    cue->closing = 0;
}

static void shutdown_monitor(void)
{
    ULONGLONG started = GetTickCount64();

    log_trace("shutdown: begin\n");
    if (keyHook) {
        UnhookWindowsHookEx(keyHook);
        keyHook = NULL;
    }
    if (g.midiIn) {
        midiInStop(g.midiIn);
        midiInClose(g.midiIn);
        g.midiIn = NULL;
    }
    if (g.midiOut) {
        midiOutClose(g.midiOut);
        g.midiOut = NULL;
    }
    if (g.asio) {
        if (g.started) g.asio->vtable->stop(g.asio);
        if (g.buffersCreated) g.asio->vtable->disposeBuffers(g.asio);
        g.asio->vtable->Release(g.asio);
        g.asio = NULL;
    }
    if (settingsPath) save_settings(settingsPath, settingsOptions);
    /* The mix is the song itself and is written nowhere else, so it goes down before
       anything a console close can cut short; the reports then take every core. */
    if (playlistMode && songExport) {
        ULONGLONG at = GetTickCount64();

        write_mix();
        log_trace("shutdown: mix written in %llu ms\n", (unsigned long long)(GetTickCount64() - at));
    }
    rating_stop();
    if (playlistMode) {
        finish_takes();
        save_song();
    }
    take_finish();
    recording_discard();
    withdraw_instrument();
    withdraw_audio_device();
    clear_loop_cue();
    if (deviceEnumerator) {
        (*(EnumeratorVtbl **)deviceEnumerator)->Release(deviceEnumerator);
        deviceEnumerator = NULL;
    }
    free_buffers();
    free_retired();
    for (int i = 0; i < stemCount; i++) if (stems[i].frames) free(stems[i].samples);
    free(stems);
    for (int i = 0; i < drumCount; i++) {
        free(drums[i].track.samples);
        free(drums[i].name);
    }
    free(drums);
    free(drumTaste);
    free(drumPeaks);
    free(drumTasted);
    drumTasted = NULL;
    for (int i = 0; i < fileDrumCount; i++) free(fileDrums[i].name);
    free(fileDrums);
    for (int i = 0; i < filePresetCount; i++) {
        free(filePresets[i].name);
        free(filePresets[i].entries);
    }
    free(filePresets);
    close_vst();
    if (consoleModeSet) SetConsoleMode(consoleInput, consoleMode);
    consoleModeSet = 0;
    if (quitEvent) SetEvent(quitEvent);
    log_trace("shutdown: done after %llu ms\n", (unsigned long long)(GetTickCount64() - started));
}

static int stream_midi(const char *device, int channel)
{
    if (channel > 16) {
        log_error("MIDI channel %d is out of range (1-16).\n", channel);
        return 1;
    }
    g.midiChannel = channel;
    g.midiStream = 1;
    if (open_midi_input(device) != 0) return 1;

    if (channel) fprintf(consoleOut, "streaming MIDI input '%s', channel %d\n", device, channel);
    else fprintf(consoleOut, "streaming MIDI input '%s', all channels\n", device);

    while (!g.quit) Sleep(5);

    shutdown_monitor();
    return 0;
}

static void usage(void)
{
    fprintf(consoleOut,
        "restless_virtuoso - play ASIO inputs on ASIO outputs\n"
        "\n"
        "Usage:\n"
        "  restless_virtuoso --list\n"
        "  restless_virtuoso [options]\n"
        "\n"
        "Options:\n"
        "  -d, --driver NAME|INDEX  ASIO driver (default: " DEFAULT_DRIVER ", else first installed)\n"
        "  -i, --in LIST            input channels, 1-based: 1,2 or 1-4 (default 1,2; \"none\" for MIDI only)\n"
        "  -o, --out LIST           output channels (default 1,2)\n"
        "      --rate HZ            sample rate (default: the driver's current rate)\n"
        "      --buffer FRAMES      ASIO buffer size (default: the driver's preferred size)\n"
        "      --midi-in DEVICE     MIDI input by index or name\n"
        "      --midi-out DEVICE    forward MIDI input to this MIDI output\n"
        "      --no-synth           disable the built-in sine synth for MIDI input\n"
        "      --no-reports         do not write the session's reports in [reports]\n"
        "  -l, --list               list ASIO drivers and MIDI devices\n"
        "  -h, --help               show this help\n");
}

static int is_json_path(const char *path)
{
    const char *dot = strrchr(path, '.');
    return dot && !_stricmp(dot, ".json");
}

static int is_folder(const char *path)
{
    DWORD attributes = GetFileAttributesA(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static int json_string(const char *text, const char *key, char *out, size_t size)
{
    const char *value = json_value(text, key);
    if (!value || *value != '"') return 0;

    const char *end = strchr(value + 1, '"');
    if (!end || end == value + 1 || (size_t)(end - value - 1) >= size) return 0;

    size_t length = (size_t)(end - value - 1);
    memcpy(out, value + 1, length);
    out[length] = 0;
    return 1;
}

static int load_settings(const char *path, Options *options)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        log_error("Could not open settings '%s'.\n", path);
        return -1;
    }

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *text = size >= 0 ? malloc((size_t)size + 1) : NULL;
    if (!text) {
        fclose(file);
        log_error("Could not read settings '%s'.\n", path);
        return -1;
    }
    text[fread(text, 1, (size_t)size, file)] = 0;
    fclose(file);

    int result = 0;
    if (!json_string(text, "instrument", options->instrument, sizeof options->instrument)) {
        log_error("Settings '%s' need an \"instrument\" string.\n", path);
        result = -1;
    } else {
        json_string(text, "samples_path", options->samplesPath, sizeof options->samplesPath);
        json_string(text, "vsts_path", options->vstsPath, sizeof options->vstsPath);
        const char *ratio = json_value(text, "samples_ratio");
        options->samplesRatio = ratio ? atoi(ratio) : 50;

        const char *scale = json_value(text, "random_scale");
        options->randomScale = scale && atoi(scale) == 1;

        const char *bend = json_value(text, "pitchbend");
        options->pitchBend = !bend || atoi(bend) != 0;

        const char *channel = json_value(text, "input-channel");
        char *stop = NULL;
        long number = channel ? strtol(channel, &stop, 10) : 0;
        if (!channel || stop == channel || number < 1) {
            log_error("Settings '%s' need a positive \"input-channel\".\n", path);
            result = -1;
        } else {
            options->inputChannel = (int)number;
            load_taste(text);
        }
    }
    free(text);
    return result;
}

static int parse_args(int argc, char **argv, Options *options)
{
    for (int i = 1; i < argc; i++) {
        const char *argument = argv[i];
        int hasValue = i + 1 < argc;

        if (!strcmp(argument, "--list") || !strcmp(argument, "-l")) options->list = 1;
        else if (!strcmp(argument, "--help") || !strcmp(argument, "-h")) { usage(); return 2; }
        else if (!strcmp(argument, "--no-synth")) options->synth = 0;
        else if (!strcmp(argument, "--no-archive")) options->archive = 0;
        else if (!strcmp(argument, "--no-reports")) options->reports = 0;
        else if (!strcmp(argument, "--driver") || !strcmp(argument, "-d")) {
            if (!hasValue) return 1;
            options->driver = argv[++i];
        } else if (!strcmp(argument, "--in") || !strcmp(argument, "-i")) {
            if (!hasValue) return 1;
            options->in = argv[++i];
        } else if (!strcmp(argument, "--out") || !strcmp(argument, "-o")) {
            if (!hasValue) return 1;
            options->out = argv[++i];
        } else if (!strcmp(argument, "--midi-in")) {
            if (!hasValue) return 1;
            options->midiIn = argv[++i];
        } else if (!strcmp(argument, "--midi-out")) {
            if (!hasValue) return 1;
            options->midiOut = argv[++i];
        } else if (!strcmp(argument, "--rate")) {
            if (!hasValue) return 1;
            options->rate = atoi(argv[++i]);
        } else if (!strcmp(argument, "--buffer")) {
            if (!hasValue) return 1;
            options->buffer = atoi(argv[++i]);
        } else {
            log_error("Unknown option '%s'.\n\n", argument);
            usage();
            return 1;
        }
    }

    if (options->rate < 0 || options->buffer < 0) {
        log_error("--rate and --buffer must not be negative.\n");
        return 1;
    }
    return 0;
}

static void pause_on_error(int exitCode)
{
    if (!exitCode) return;
    fprintf(consoleOut, "\nPress Enter to close...");
    fflush(consoleOut);
    getchar();
}

static int run(int argc, char **argv, const wchar_t *folder)
{
    log_trace("run start\n");
    Options options;
    memset(&options, 0, sizeof options);
    options.synth = 1;
    options.archive = 1;
    options.reports = 1;

    const char *settings = !folder && argc > 1 && is_json_path(argv[1]) ? argv[1] : NULL;
    if (settings && load_settings(settings, &options) != 0) return 1;
    settingsPath = settings;
    settingsOptions = &options;

    int parsed = parse_args(argc - (settings ? 1 : 0), argv + (settings ? 1 : 0), &options);
    if (parsed == 2) return 0;
    if (parsed != 0) return 1;
    log_trace("arguments parsed\n");
    if (options.list) {
        list_devices();
        return 0;
    }

    memset(&g, 0, sizeof g);
    g.volume = 1.0f;
    limitGain = 1.0f;
    g.synthEnabled = options.synth;
    g.samplesRatio = options.samplesRatio;
    g.pitchBend = options.pitchBend;
    ratingReports = options.reports;
    g.midiInIndex = -1;
    g.midiOutIndex = -1;

    callbacks.bufferSwitch = on_buffer_switch;
    callbacks.sampleRateDidChange = on_sample_rate_changed;
    callbacks.asioMessage = on_asio_message;
    callbacks.bufferSwitchTimeInfo = on_buffer_switch_time_info;

    SetConsoleTitleA("restless_virtuoso");
    place_console_window();
    /* The rating thread shares the feed, the module's members, the recording and the
       stems' audio with the other threads, so their locks exist before any of them
       runs. */
    InitializeCriticalSection(&ratingLock);
    InitializeCriticalSection(&ratingModuleLock);
    InitializeCriticalSection(&recordingLock);
    InitializeCriticalSection(&stemLock);
    InitializeCriticalSection(&crucibleLock);
    quitEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    SetConsoleCtrlHandler(ctrl_handler, TRUE);

    char names[64][128];
    int driverCount = list_drivers(names, 64);

    if (folder) {
        playlistMode = 1;
        if (start_playlist_w(folder, options.archive) != 0) return 1;
    } else if (options.instrument[0]) {
        if (is_folder(options.instrument)) {
            playlistMode = 1;
            if (start_playlist(options.instrument, options.archive) != 0) return 1;
        } else if (resolve_driver(options.instrument, names, driverCount)) {
            if (!options.driver) options.driver = options.instrument;
        } else if (resolve_midi_in(options.instrument) >= 0) {
            if (!options.samplesPath[0] && !options.vstsPath[0]) {
                int result = stream_midi(options.instrument, options.inputChannel);
                fprintf(consoleOut, "\n");
                return result;
            }
            if (options.inputChannel > 16) {
                log_error("MIDI channel %d is out of range (1-16).\n", options.inputChannel);
                return 1;
            }
            instrumentMode = 1;
            instrumentName = options.instrument;
            g.synthEnabled = 0;
            g.midiChannel = options.inputChannel;
            if (!options.midiIn) options.midiIn = options.instrument;
        } else {
            log_error("Instrument '%s' is neither a folder of audio files, an installed ASIO driver "
                      "nor a MIDI input.\n", options.instrument);
            list_devices();
            return 1;
        }
    }

    HWND window = create_window(GetModuleHandleA(NULL));
    if (!window) {
        log_error("Could not create the ASIO message window.\n");
        return 1;
    }
    log_trace("window %p\n", (void *)window);
    if (instrumentMode) {
        keyHook = SetWindowsHookExA(WH_KEYBOARD_LL, key_proc, GetModuleHandleA(NULL), 0);
        if (keyHook)
            log_trace("hotkey hook installed for '%s', pid %lu\n", instrumentName ? instrumentName : "",
                      (unsigned long)GetCurrentProcessId());
        else
            log_error("The hotkey hook could not be installed (0x%08lx).\n",
                      (unsigned long)GetLastError());
    }

    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) {
        log_error("COM initialization failed (0x%08lx).\n", (unsigned long)com);
        DestroyWindow(window);
        return 1;
    }
    log_trace("com 0x%08lx\n", (unsigned long)com);
    open_master_volume();
    g.volume = read_master_volume();

    const char *driver = resolve_driver(options.driver ? options.driver : DEFAULT_DRIVER, names, driverCount);
    if (!driver && !options.driver) driver = resolve_driver(NULL, names, driverCount);
    if (!driver) {
        if (!driverCount) log_error("No ASIO driver is installed.\n");
        else {
            log_error("ASIO driver '%s' not found. Installed drivers:\n", options.driver);
            for (int i = 0; i < driverCount; i++) log_error("  %d  %s\n", i, names[i]);
        }
        shutdown_monitor();
        DestroyWindow(window);
        if (SUCCEEDED(com)) CoUninitialize();
        return 1;
    }
    log_trace("driver '%s'\n", driver);

    int exitCode = 1;
    if (open_driver(driver, window) != 0) goto done;
    log_trace("driver opened\n");

    if (playlistMode || instrumentMode) {
        if (select_channels(options.in, g.inCount, g.inCh, &g.nIn, 0, "input") != 0) goto done;
    } else if (options.inputChannel > 0 && !options.in) {
        if (options.inputChannel > g.inCount) {
            log_error("input-channel %d is out of range (the driver has %d inputs).\n",
                      options.inputChannel, g.inCount);
            goto done;
        }
        g.inCh[0] = options.inputChannel - 1;
        g.nIn = 1;
    } else if (select_channels(options.in, g.inCount, g.inCh, &g.nIn, 2, "input") != 0) {
        goto done;
    }
    if (select_channels(options.out, g.outCount, g.outCh, &g.nOut, 2, "output") != 0) goto done;

    if (g.nOut == 0) {
        log_error("At least one output channel is required.\n");
        goto done;
    }
    if (g.nIn == 0 && !options.midiIn && !playlistMode) {
        log_error("No input channels and no MIDI input, so there is nothing to play.\n");
        goto done;
    }

    if (options.midiIn && open_midi_input(options.midiIn) != 0) goto done;
    if (options.midiOut && open_midi_output(options.midiOut) != 0) goto done;

    if (setup_rate(options.rate) != 0) goto done;
    if (setup_buffer(options.buffer) != 0) goto done;
    open_cue();
    if (playlistMode || instrumentMode) load_song();
    if (playlistMode && songLoopSet) {
        playlist_latch_loop();
        playlist_place_tracks();
    }
    if (options.randomScale) {
        scaleFollow = 1;
        follow_scale();
        if (!scaleMask) draw_scale();
    }
    if (instrumentMode) {
        if (options.samplesPath[0]) load_drums(options.samplesPath);
        if (options.vstsPath[0]) load_vsts(options.vstsPath);
        int previous = last_sound_number();
        if (!previous || restore_sound(previous) != 0) {
            choose_sound(options.samplesRatio);
            if (!g.samplesSound) start_drawn_vst();
        }
    }
    log_trace("rate and buffer set\n");
    if (create_buffers() != 0) goto done;
    log_trace("buffers created\n");
    rating_start();

    if (playlistMode) {
        fprintf(consoleOut, "  %d audio files mixed from ", stemCount);
        print_wide_path(playlistFolder);
        fprintf(consoleOut, "\n");
    }
    print_sound("sound ");

    if (g.midiInIndex >= 0) {
        MIDIINCAPS caps;
        if (midiInGetDevCaps((UINT)g.midiInIndex, &caps, sizeof caps) == MMSYSERR_NOERROR)
            fprintf(consoleOut, "  MIDI in %d (%s)%s\n", g.midiInIndex, caps.szPname, g.synthEnabled ? ", sine synth on" : "");
    }
    if (g.midiOutIndex >= 0) {
        MIDIOUTCAPS caps;
        if (midiOutGetDevCaps((UINT)g.midiOutIndex, &caps, sizeof caps) == MMSYSERR_NOERROR)
            fprintf(consoleOut, "  MIDI thru -> %d (%s)\n", g.midiOutIndex, caps.szPname);
    }

    if (playlistMode) publish_palette(playlistFolder);
    take_join();
    if (instrumentMode) add_sound_mark(g.soundNumber, (ULONGLONG)audioClock);
    if (playlistMode) send_loop_start(0);
    if (g.asio->vtable->start(g.asio) != ASE_OK) {
        log_error("ASIOStart failed.\n");
        goto done;
    }
    g.started = 1;
    songLive = 1;
    log_trace("started\n");

    init_console_input();

    ULONGLONG lastDraw = 0;
    while (!g.quit) {
        pump_messages();

        int step = pendingStep;
        pendingStep = 0;
        if (step) step_sound(step);

        if (InterlockedExchange(&g.reset, 0)) {
            log_line("driver settings changed, reconfiguring");
            if (g.started) {
                g.asio->vtable->stop(g.asio);
                g.started = 0;
            }
            if (g.buffersCreated) {
                g.asio->vtable->disposeBuffers(g.asio);
                g.buffersCreated = 0;
            }
            free_buffers();
            vst_stop();

            if (setup_rate(0) != 0 || setup_buffer(options.buffer) != 0 ||
                vst_start() != 0 || create_buffers() != 0 ||
                g.asio->vtable->start(g.asio) != ASE_OK) {
                log_line("could not reopen the ASIO buffers; restart the program");
                break;
            }
            g.started = 1;
            lastDraw = 0;
        }

        if (take.active && take.palette && WaitForSingleObject(take.palette, 0) == WAIT_OBJECT_0) {
            if (g.started) {
                g.asio->vtable->stop(g.asio);
                g.started = 0;
            }
            take_finish();
            if (g.asio->vtable->start(g.asio) == ASE_OK) g.started = 1;
            lastDraw = 0;
        }
        if (playlistMode && InterlockedExchange(&loopReported, 0)) log_playlist("loop ended", loopElapsed);
        if (playlistMode) follow_song_loop();
        if (playlistMode && InterlockedExchange(&playlistRefresh, 0)) {
            refresh_playlist();
            lastDraw = 0;
        }
        take_open();
        take_flush();

        read_console_input();
        sync_song();
        follow_song_sound();
        sync_vst_editor();

        ULONGLONG now = GetTickCount64();
        if (now - lastDraw >= 100) {
            g.volume = read_master_volume();
            if (playlistMode) mute_stems();
            else if (instrumentMode) announce_instrument();
            else announce_audio_device();
            rating_poll();
            draw_meters();
            lastDraw = now;
        }
        Sleep(5);
    }

    exitCode = 0;

done:
    shutdown_monitor();
    DestroyWindow(window);
    if (SUCCEEDED(com)) CoUninitialize();
    fprintf(consoleOut, "\n");
    return exitCode;
}

static wchar_t *dropped_folder(void)
{
    int count = 0;
    LPWSTR *arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments) return NULL;

    wchar_t *folder = NULL;
    if (count > 1) {
        wchar_t *path = long_path(arguments[1]);
        if (path && is_folder_w(path)) {
            size_t length = wcslen(path);
            wchar_t *stems = malloc((length + 9) * sizeof(wchar_t));
            if (stems) {
                swprintf(stems, length + 9, L"%ls%ls[stems]", path, path[length - 1] == L'\\' ? L"" : L"\\");
                if (is_folder_w(stems)) {
                    free(path);
                    path = stems;
                } else free(stems);
            }
            folder = path;
        } else free(path);
    }
    LocalFree(arguments);
    return folder;
}

static int crucible_worker_key(wchar_t *key, size_t size)
{
    int count = 0, found = 0;
    LPWSTR *arguments = CommandLineToArgvW(GetCommandLineW(), &count);

    if (arguments) {
        if (count >= 3 && !wcscmp(arguments[1], L"--crucible") && arguments[2][0]) {
            wcsncpy(key, arguments[2], size - 1);
            key[size - 1] = 0;
            found = 1;
        }
        LocalFree(arguments);
    }
    return found;
}

int main(int argc, char **argv)
{
    SetUnhandledExceptionFilter(crash_handler);
    srand((unsigned)GetTickCount64());
    wchar_t workerKey[1200];
    if (crucible_worker_key(workerKey, sizeof workerKey / sizeof *workerKey))
        return run_crucible_worker(workerKey);
    if (argc == 1 && spawn_random_stems()) return 0;
    open_error_log();
    capture_plugins();

    /* A launcher that has nothing else to say logs nothing of its own, so the instance
       it started opens its log with the line naming itself and the folder it plays. */
    wchar_t *folder = dropped_folder();
    if (folder)
        log_trace("started stems instance %lu on '%ls'\n",
                  (unsigned long)GetCurrentProcessId(), folder);

    int exitCode = run(argc - (folder ? 1 : 0), argv + (folder ? 1 : 0), folder);
    if (quitEvent) SetEvent(quitEvent);
    pause_on_error(exitCode);
    if (errorLog) fclose(errorLog);
    return exitCode;
}
