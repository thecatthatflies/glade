// Windows kernel objects + synchronization on pthreads (see sync.c).
#pragma once
#include <pthread.h>
#include <stdint.h>
#include "pe.h"

typedef uint16_t WCHAR;
typedef int BOOL;
typedef uint32_t DWORD;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

enum { K_EVENT = 1, K_MUTEX, K_SEMAPHORE, K_THREAD, K_FILE, K_MAPPING };

typedef struct kobj {
    int type, refs;
    int manual_reset, signaled;      // events, threads (signaled = exited)
    int count, max;                  // mutex recursion count / semaphore count
    pthread_t owner;                 // mutex owner
    void (*close)(struct kobj *);    // optional destructor (files, threads)
    void *data;                      // type-specific payload
} kobj;

void *handle_new(kobj *o);
kobj *handle_get(void *h);
// Hold the object lock while changing kobj state from other modules; broadcast after.
void sync_lock(void);
void sync_unlock(void);
void sync_signal_all(void);
// Queue an APC (Windows calling convention, one argument) for a thread (see sync.c).
void sync_queue_apc(pthread_t target, void *fn, uintptr_t data);

WINAPI void *s_CreateEventW(void *, BOOL, BOOL, const WCHAR *);
WINAPI void *s_CreateEventExW(void *, const WCHAR *, DWORD, DWORD);
WINAPI void *s_CreateMutexW(void *, BOOL, const WCHAR *);
WINAPI void *s_CreateSemaphoreW(void *, int32_t, int32_t, const WCHAR *);
WINAPI void *s_CreateSemaphoreExW(void *, int32_t, int32_t, const WCHAR *, DWORD, DWORD);
WINAPI BOOL s_CloseHandle(void *);
WINAPI BOOL s_DuplicateHandle(void *, void *, void *, void **, DWORD, BOOL, DWORD);
WINAPI BOOL s_SetEvent(void *);
WINAPI BOOL s_ResetEvent(void *);
WINAPI BOOL s_ReleaseMutex(void *);
WINAPI BOOL s_ReleaseSemaphore(void *, int32_t, int32_t *);
WINAPI DWORD s_WaitForMultipleObjectsEx(DWORD, void *const *, BOOL, DWORD, BOOL);
WINAPI DWORD s_WaitForSingleObjectEx(void *, DWORD, BOOL);
WINAPI DWORD s_WaitForSingleObject(void *, DWORD);
WINAPI void s_InitializeSRWLock(void **);
WINAPI void s_AcquireSRWLockExclusive(void **);
WINAPI void s_AcquireSRWLockShared(void **);
WINAPI void s_ReleaseSRWLockExclusive(void **);
WINAPI void s_ReleaseSRWLockShared(void **);
WINAPI BOOL s_TryAcquireSRWLockExclusive(void **);
WINAPI void s_InitializeConditionVariable(void **);
WINAPI void s_WakeConditionVariable(void **);
WINAPI void s_WakeAllConditionVariable(void **);
WINAPI BOOL s_SleepConditionVariableCS(void **, void *, DWORD);
WINAPI void s_Sleep(DWORD);
WINAPI DWORD s_SleepEx(DWORD, BOOL);
WINAPI BOOL s_SwitchToThread(void);
