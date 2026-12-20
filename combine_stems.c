/* Combines every group of colliding WAV stems beside this exe into one mono WAV per
   member, summing their samples with no fades. Copy the exe into a [stems] folder and
   double-click it. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>

#define DR_WAV_IMPLEMENTATION
#include "analysis/dr_wav.h"

#define SIZE 4096
#define NAME 1024

enum { MODE_AUDIO, MODE_SAMPLES, MODE_SYNTH };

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

static int same_audio_device(const wchar_t *a, const wchar_t *b)
{
    wchar_t baseA[NAME], baseB[NAME];

    if (!_wcsicmp(a, b)) return 1;
    device_base(a, baseA, NAME);
    device_base(b, baseB, NAME);
    return !_wcsicmp(baseA, b) || !_wcsicmp(a, baseB) || !_wcsicmp(baseA, baseB);
}

/* The app's stem collision rule: drum sets with every drum set, VST presets with the
   same sound number, audio takes with the same device input. */
static int stems_collide(const wchar_t *a, const wchar_t *b)
{
    const wchar_t *nameA, *nameB;
    int numberA = stem_parts(a, &nameA), numberB = stem_parts(b, &nameB);
    int mode = kind_mode(nameA);
    if (mode != kind_mode(nameB)) return 0;
    if (mode == MODE_SAMPLES) return 1;
    if (numberA != numberB) return 0;
    if (mode == MODE_SYNTH) return 1;

    wchar_t deviceA[NAME], deviceB[NAME];
    stem_device(a, deviceA, NAME);
    stem_device(b, deviceB, NAME);
    return same_audio_device(deviceA, deviceB);
}

static int is_wav(const wchar_t *name)
{
    const wchar_t *dot = wcsrchr(name, L'.');
    return dot && !_wcsicmp(dot, L".wav");
}

static int compare_names(const void *a, const void *b)
{
    return _wcsicmp(*(const wchar_t *const *)a, *(const wchar_t *const *)b);
}

static int load_audio(const wchar_t *path, float **samples, drwav_uint64 *frames,
                      unsigned *channels, unsigned *rate)
{
    drwav in;
    if (!drwav_init_file_w(&in, path, NULL)) return 0;

    drwav_uint64 count = in.totalPCMFrameCount;
    *channels = in.channels;
    *rate = in.sampleRate;
    *frames = count;
    *samples = count ? malloc((size_t)count * in.channels * sizeof **samples) : NULL;
    if (count && !*samples) {
        drwav_uninit(&in);
        return 0;
    }
    if (count != drwav_read_pcm_frames_f32(&in, count, *samples)) {
        free(*samples);
        *samples = NULL;
        drwav_uninit(&in);
        return 0;
    }
    drwav_uninit(&in);
    return 1;
}

static int write_wav(const wchar_t *path, const float *samples, drwav_uint64 frames, unsigned rate)
{
    drwav_data_format format;
    drwav file;
    drwav_int16 *block;

    memset(&format, 0, sizeof format);
    format.container = drwav_container_riff;
    format.format = DR_WAVE_FORMAT_PCM;
    format.channels = 1;
    format.sampleRate = rate;
    format.bitsPerSample = 16;

    block = malloc(4096 * sizeof *block);
    if (!block || !drwav_init_file_write_w(&file, path, &format, NULL)) {
        free(block);
        return 0;
    }
    for (drwav_uint64 written = 0; written < frames;) {
        drwav_uint64 count = frames - written < 4096 ? frames - written : 4096;
        drwav_f32_to_s16(block, samples + written, (size_t)count);
        drwav_write_pcm_frames(&file, count, block);
        written += count;
    }
    drwav_uninit(&file);
    free(block);
    return 1;
}

static int replace_file(const wchar_t *from, const wchar_t *to)
{
    for (int tries = 0; tries < 20; tries++) {
        if (MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 1;
        DWORD error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) return 0;
        Sleep(10);
    }
    return 0;
}

static int delete_file(const wchar_t *path)
{
    for (int tries = 0; tries < 20; tries++) {
        if (DeleteFileW(path)) return 1;
        DWORD error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) return 0;
        Sleep(10);
    }
    return 0;
}

static int shorter_name(const wchar_t *a, const wchar_t *b)
{
    size_t lengthA = wcslen(a), lengthB = wcslen(b);
    return lengthA != lengthB ? lengthA < lengthB : _wcsicmp(a, b) < 0;
}

static void combine_group(const wchar_t *folder, wchar_t **files, const int *group, int count)
{
    int target = 0;
    for (int i = 1; i < count; i++)
        if (shorter_name(files[group[i]], files[group[target]])) target = i;

    wchar_t targetPath[SIZE];
    swprintf(targetPath, SIZE, L"%ls%ls", folder, files[group[target]]);

    float *mix = NULL, *old = NULL;
    drwav_uint64 total = 0, frames = 0;
    unsigned rate = 0, channels = 0;

    if (!load_audio(targetPath, &mix, &total, &channels, &rate) || !rate) {
        wprintf(L"%ls: could not read; skipped\n", files[group[target]]);
        free(mix);
        return;
    }
    for (drwav_uint64 at = 0; at < total; at++) {
        float value = 0.0f;
        for (unsigned c = 0; c < channels; c++) value += mix[at * channels + c];
        mix[at] = value / (float)channels;
    }

    int *joined = calloc((size_t)count, sizeof *joined);
    if (!joined) {
        free(mix);
        return;
    }
    joined[target] = 1;
    int joinedCount = 1;

    for (int i = 0; i < count; i++) {
        if (i == target) continue;
        wchar_t path[SIZE];
        swprintf(path, SIZE, L"%ls%ls", folder, files[group[i]]);
        unsigned fileRate = 0;
        if (!load_audio(path, &old, &frames, &channels, &fileRate)) {
            wprintf(L"%ls: could not read; kept apart\n", files[group[i]]);
            continue;
        }
        if (fileRate != rate) {
            wprintf(L"%ls: different sample rate; kept apart\n", files[group[i]]);
            free(old);
            old = NULL;
            continue;
        }
        if (frames > total) {
            float *grown = realloc(mix, (size_t)frames * sizeof *grown);
            if (!grown) {
                free(old);
                old = NULL;
                continue;
            }
            memset(grown + total, 0, (size_t)(frames - total) * sizeof *grown);
            mix = grown;
            total = frames;
        }
        for (drwav_uint64 at = 0; at < frames; at++) {
            float value = 0.0f;
            for (unsigned c = 0; c < channels; c++) value += old[at * channels + c];
            mix[at] += value / (float)channels;
        }
        free(old);
        old = NULL;
        joined[i] = 1;
        joinedCount++;
    }

    if (joinedCount > 1) {
        wchar_t temp[SIZE];
        swprintf(temp, SIZE, L"%ls.tmp", targetPath);
        int ok = write_wav(temp, mix, total, rate);
        if (ok) ok = replace_file(temp, targetPath);
        if (ok) {
            wprintf(L"%ls <- %d combined stems\n", files[group[target]], joinedCount);
            for (int i = 0; i < count; i++) {
                if (i == target || !joined[i]) continue;
                wchar_t path[SIZE];
                swprintf(path, SIZE, L"%ls%ls", folder, files[group[i]]);
                if (!delete_file(path))
                    wprintf(L"%ls: could not delete\n", files[group[i]]);
            }
        } else {
            DeleteFileW(temp);
            wprintf(L"%ls: could not write; group unchanged\n", files[group[target]]);
        }
    }

    free(joined);
    free(mix);
}

int main(void)
{
    wchar_t folder[SIZE], mask[SIZE];
    WIN32_FIND_DATAW found;
    wchar_t **files = NULL;
    int count = 0, alloc = 0;

    _setmode(_fileno(stdout), _O_U16TEXT);

    if (!GetModuleFileNameW(NULL, folder, SIZE)) return 1;
    wchar_t *slash = wcsrchr(folder, L'\\');
    if (!slash) return 1;
    slash[1] = 0;
    swprintf(mask, SIZE, L"%ls*.wav", folder);

    HANDLE find = FindFirstFileW(mask, &found);
    int more = find != INVALID_HANDLE_VALUE;
    for (; more; more = FindNextFileW(find, &found)) {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_wav(found.cFileName)) continue;
        if (count == alloc) {
            int grown = alloc ? alloc * 2 : 32;
            wchar_t **bigger = realloc(files, (size_t)grown * sizeof *bigger);
            if (!bigger) break;
            files = bigger;
            alloc = grown;
        }
        size_t length = wcslen(found.cFileName) + 1;
        files[count] = malloc(length * sizeof *files[count]);
        if (!files[count]) break;
        memcpy(files[count], found.cFileName, length * sizeof *files[count]);
        count++;
    }
    if (find != INVALID_HANDLE_VALUE) FindClose(find);

    if (count > 1) qsort(files, (size_t)count, sizeof *files, compare_names);
    int *done = calloc((size_t)(count ? count : 1), sizeof *done);
    int *group = malloc((size_t)(count ? count : 1) * sizeof *group);
    if (done && group) {
        for (int i = 0; i < count; i++) {
            if (done[i]) continue;
            int members = 0;
            for (int j = 0; j < count; j++)
                if (!done[j] && stems_collide(files[i], files[j])) {
                    done[j] = 1;
                    group[members++] = j;
                }
            if (members > 1) combine_group(folder, files, group, members);
        }
    }

    free(group);
    free(done);
    for (int i = 0; i < count; i++) free(files[i]);
    free(files);

    wprintf(L"\nPress Enter to exit...");
    fflush(stdout);
    getwchar();
    return 0;
}
