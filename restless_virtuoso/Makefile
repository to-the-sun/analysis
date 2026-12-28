WIN_CC = $(shell which x86_64-w64-mingw32-gcc 2>/dev/null || echo /tmp/llvm-mingw-20240619-ucrt-ubuntu-20.04-x86_64/bin/x86_64-w64-mingw32-gcc)
CFLAGS = -O2 -Wall -Wextra -std=c11
LDLIBS = -lwinmm -lole32 -luser32 -ladvapi32 -lshell32

all: restless_virtuoso.exe reanalyze_report.exe

restless_virtuoso.exe: restless_virtuoso.c dsp.c report.c rating_grid.c ../analysis/cumulative_flux.c ../analysis/cumulative_flux.h ../analysis/selfsimilarity/selfsimilarity.c ../analysis/crossfade.c ../analysis/crossfade.h ../analysis/selfsimilarity/selfsimilarity.h asio_abi.h dsp.h report.h rating_grid.h report_page.h vst_abi.h dr_flac.h dr_mp3.h stb_vorbis.c ../analysis/dr_wav.h
	$(WIN_CC) $(CFLAGS) restless_virtuoso.c dsp.c report.c rating_grid.c ../analysis/cumulative_flux.c ../analysis/selfsimilarity/selfsimilarity.c ../analysis/crossfade.c -o $@ $(LDLIBS)

reanalyze_report.exe: reanalyze.c report.c rating_grid.c ../analysis/cumulative_flux.c ../analysis/cumulative_flux.h ../analysis/selfsimilarity/selfsimilarity.c ../analysis/crossfade.c ../analysis/crossfade.h ../analysis/selfsimilarity/selfsimilarity.h report.h rating_grid.h report_page.h ../analysis/dr_wav.h
	$(WIN_CC) $(CFLAGS) -mwindows reanalyze.c report.c rating_grid.c ../analysis/cumulative_flux.c ../analysis/selfsimilarity/selfsimilarity.c -o $@ -lwinmm -lole32 -luser32 -ladvapi32 -lshell32 -lgdi32

clean:
	rm -f restless_virtuoso.exe reanalyze_report.exe

.PHONY: all clean
