// Stand-in for the macOS SDK's string.h when compiling lifted code on another OS. Lifted code only
// uses these; clang treats them as builtins and inlines the fixed-size copies.
#pragma once
typedef unsigned long size_t;
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
