/* Fades every WAV beside this exe: in from silence at its first sound and out to
   silence at its last, over the length each edge's peak asks for, as crossfade.c
   fades the analyzer's stems. */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>

#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"
#include "crossfade.h"

#define LOW 999.0
#define HIGH_MS 4999.0
#define GATE 0.001  /* the app's TASTE_GATE: a frame at or below it is silence */
#define SIZE 4096

static double frame_peak(const float *x, drwav_uint64 frame, unsigned ch)
{
    double peak = 0.0;
    for (unsigned c = 0; c < ch; c++) {
        double v = fabs(x[frame * ch + c]);
        if (v > peak) peak = v;
    }
    return peak;
}

static double window_peak(const float *x, drwav_uint64 from, drwav_uint64 to, unsigned ch)
{
    double peak = 0.0;
    for (drwav_uint64 i = from; i < to; i++) {
        double v = frame_peak(x, i, ch);
        if (v > peak) peak = v;
    }
    return peak;
}

/* The ramp's running peak starts at the peak of the edge it fades, so a fade
   over a quiet sample still lasts as long as that edge's sound asks for. The two
   edges split the sound, so a short one keeps both fades. */
static void fade(float *x, drwav_uint64 frames, unsigned ch, unsigned rate)
{
    drwav_uint64 on = 0, off = 0, width, span;
    double gain;
    t_ramp_state ramp;

    for (drwav_uint64 i = 0; i < frames; i++) {
        if (frame_peak(x, i, ch) <= GATE) continue;
        if (!off) on = i;
        off = i + 1;
    }
    span = off - on;
    width = (drwav_uint64)(rate * HIGH_MS / 1000.0) + 1;
    if (width > span / 2) width = span / 2;
    if (!width) return;

    ramp_init(&ramp, rate, HIGH_MS);
    ramp.last_amp = window_peak(x, on, on + width, ch);
    for (drwav_uint64 i = on; i < on + width; i++) {
        ramp_process(&ramp, frame_peak(x, i, ch), i == on ? -1.0 : 0.0, (long long)(i - on),
                     rate, LOW, HIGH_MS, &gain);
        for (unsigned c = 0; c < ch; c++) x[i * ch + c] = (float)(x[i * ch + c] * gain);
    }

    ramp_init(&ramp, rate, HIGH_MS);
    ramp.last_amp = window_peak(x, off - width, off, ch);
    for (drwav_uint64 i = off; i-- > off - width;) {
        ramp_process(&ramp, frame_peak(x, i, ch), i + 1 == off ? -1.0 : 0.0,
                     (long long)(off - 1 - i), rate, LOW, HIGH_MS, &gain);
        for (unsigned c = 0; c < ch; c++) x[i * ch + c] = (float)(x[i * ch + c] * gain);
    }
}

static int fade_file(const wchar_t *path)
{
    drwav in, out;
    if (!drwav_init_file_w(&in, path, NULL)) return 0;

    unsigned ch = in.channels, rate = in.sampleRate;
    drwav_uint64 frames = in.totalPCMFrameCount;
    float *x = frames ? malloc((size_t)frames * ch * sizeof *x) : NULL;
    if (!x) {
        drwav_uninit(&in);
        return 0;
    }
    drwav_read_pcm_frames_f32(&in, frames, x);
    drwav_uninit(&in);

    fade(x, frames, ch, rate);

    drwav_int16 *pcm = malloc((size_t)(frames ? frames : 1) * ch * sizeof *pcm);
    if (!pcm) {
        free(x);
        return 0;
    }
    drwav_f32_to_s16(pcm, x, (size_t)frames * ch);
    free(x);

    wchar_t tmp[SIZE];
    swprintf(tmp, SIZE, L"%ls.tmp", path);
    drwav_data_format format = {drwav_container_riff, DR_WAVE_FORMAT_PCM, ch, rate, 16};

    int ok = drwav_init_file_write_w(&out, tmp, &format, NULL);
    if (ok) {
        drwav_write_pcm_frames(&out, frames, pcm);
        drwav_uninit(&out);
        ok = MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
        if (!ok) DeleteFileW(tmp);
    }
    free(pcm);
    return ok;
}

int main(void)
{
    wchar_t folder[SIZE], mask[SIZE], file[SIZE];
    WIN32_FIND_DATAW found;

    _setmode(_fileno(stdout), _O_U16TEXT);

    if (!GetModuleFileNameW(NULL, folder, SIZE)) return 1;
    wchar_t *slash = wcsrchr(folder, L'\\');
    if (!slash) return 1;
    slash[1] = 0;
    swprintf(mask, SIZE, L"%ls*.wav", folder);

    HANDLE find = FindFirstFileW(mask, &found);
    int more = find != INVALID_HANDLE_VALUE;
    for (; more; more = FindNextFileW(find, &found)) {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        swprintf(file, SIZE, L"%ls%ls", folder, found.cFileName);
        wprintf(L"%ls: %ls\n", found.cFileName, fade_file(file) ? L"faded" : L"skipped");
    }
    if (find != INVALID_HANDLE_VALUE) FindClose(find);

    wprintf(L"\nPress Enter to exit...");
    getwchar();
    return 0;
}
