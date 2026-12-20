# Makefile for analysis tools

WIN_CC = $(shell which x86_64-w64-mingw32-gcc 2>/dev/null || echo /tmp/llvm-mingw-20240619-ucrt-ubuntu-20.04-x86_64/bin/x86_64-w64-mingw32-gcc)

all:
	$(MAKE) -C analysis all

win:
	$(MAKE) -C analysis win

clean:
	$(MAKE) -C analysis clean

.PHONY: all win clean
