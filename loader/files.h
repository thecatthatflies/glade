// Files, directories, mappings, virtual memory (see files.c) + string/path helpers.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "sync.h"

size_t w_len(const WCHAR *s);
void w_to_utf8(const WCHAR *s, char *out, size_t cap);
size_t utf8_to_w(const char *s, WCHAR *out, size_t cap);
void win_path_to_mac(const WCHAR *w, char *out, size_t cap);
void mac_path_to_win(const char *mac, WCHAR *out, size_t cap);
int file_fd(void *h);

WINAPI void *s_CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, void *);
WINAPI BOOL s_ReadFile(void *, void *, DWORD, DWORD *, void *);
WINAPI BOOL s_WriteFile(void *, const void *, DWORD, DWORD *, void *);
WINAPI BOOL s_GetFileSizeEx(void *, int64_t *);
WINAPI BOOL s_SetFilePointerEx(void *, int64_t, int64_t *, DWORD);
WINAPI DWORD s_SetFilePointer(void *, int32_t, int32_t *, DWORD);
WINAPI BOOL s_SetEndOfFile(void *);
WINAPI BOOL s_FlushFileBuffers(void *);
WINAPI BOOL s_GetFileAttributesExW(const WCHAR *, int, uint8_t *);
WINAPI BOOL s_SetFileAttributesW(const WCHAR *, DWORD);
WINAPI BOOL s_GetFileInformationByHandleEx(void *, int, uint8_t *, DWORD);
WINAPI BOOL s_DeleteFileW(const WCHAR *);
WINAPI BOOL s_CreateDirectoryW(const WCHAR *, void *);
WINAPI BOOL s_RemoveDirectoryW(const WCHAR *);
WINAPI BOOL s_MoveFileExW(const WCHAR *, const WCHAR *, DWORD);
WINAPI BOOL s_CopyFileW(const WCHAR *, const WCHAR *, BOOL);
WINAPI void *s_FindFirstFileExW(const WCHAR *, int, uint8_t *, int, void *, DWORD);
WINAPI BOOL s_FindNextFileW(void *, uint8_t *);
WINAPI BOOL s_FindClose(void *);
WINAPI DWORD s_GetCurrentDirectoryW(DWORD, WCHAR *);
WINAPI DWORD s_GetTempPathW(DWORD, WCHAR *);
WINAPI DWORD s_GetLongPathNameW(const WCHAR *, WCHAR *, DWORD);
WINAPI void *s_CreateFileMappingW(void *, void *, DWORD, DWORD, DWORD, const WCHAR *);
WINAPI void *s_MapViewOfFile(void *, DWORD, DWORD, DWORD, size_t);
WINAPI BOOL s_UnmapViewOfFile(const void *);
WINAPI void *s_VirtualAlloc(void *, size_t, DWORD, DWORD);
WINAPI BOOL s_VirtualFree(void *, size_t, DWORD);
WINAPI size_t s_VirtualQuery(const void *, uint8_t *, size_t);
