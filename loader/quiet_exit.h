// Stop the process on purpose WITHOUT crashing: a crash (abort, SIGSEGV...) makes macOS show a
// "quit unexpectedly" crash-report window, which pops up over whatever the user is doing.
// Diagnostics are printed before calling this; _exit skips that window entirely.
#pragma once
#include <stdio.h>
#include <unistd.h>
static inline void quiet_exit(void) { fflush(stderr); fflush(stdout); _exit(70); }
