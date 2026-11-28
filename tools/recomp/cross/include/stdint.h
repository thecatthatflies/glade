// Stand-in for the macOS SDK's stdint.h when compiling lifted code on another OS (see
// tools/recomp/cross/build.sh). Types match x86_64 macOS (LP64, uint64_t is unsigned long long).
#pragma once
typedef signed char int8_t;
typedef short int16_t;
typedef int int32_t;
typedef long long int64_t;
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
typedef long intptr_t;
typedef unsigned long uintptr_t;
