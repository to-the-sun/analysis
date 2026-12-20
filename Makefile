# Makefile for analysis tools

WIN_CC = $(shell which x86_64-w64-mingw32-gcc 2>/dev/null || echo /tmp/llvm-mingw-20240619-ucrt-ubuntu-20.04-x86_64/bin/x86_64-w64-mingw32-gcc)

all:
	$(MAKE) -C analysis all
	$(MAKE) combine_stems.exe

combine_stems.exe: combine_stems.c analysis/dr_wav.h
	$(WIN_CC) -O3 -Wall -Wextra combine_stems.c -o $@

win:
	$(MAKE) -C analysis win

clean:
	$(MAKE) -C analysis clean
	rm -f combine_stems.exe

.PHONY: all win clean
