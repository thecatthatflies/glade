// Winsock (WS2_32) and OLE string (OLEAUT32) shims.
// Networking: WSAStartup and the byte-order helpers work; anything that would open a socket
// fails like a PC with no network (the game is single-player). Many WS2_32 imports are by
// ordinal, so they are registered as "#<ordinal>" (see the table in shims.c).
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sync.h"

#define WSAENETDOWN 10050
static DWORD wsa_error;

WINAPI int s_WSAStartup(uint16_t ver, uint8_t *data) {
    // WSADATA (x64): wVersion, wHighVersion, iMaxSockets, iMaxUdpDg, lpVendorInfo, szDescription[257], szSystemStatus[129]
    memset(data, 0, 408);
    *(uint16_t *)data = ver; *(uint16_t *)(data + 2) = 0x0202;
    strcpy((char *)data + 16, "WinSock 2.0 (wisps-port)");
    strcpy((char *)data + 16 + 257, "Running");
    return 0;
}
WINAPI int s_WSACleanup(void) { return 0; }
WINAPI int s_WSAGetLastError(void) { return (int)wsa_error; }
WINAPI uint32_t s_htonl(uint32_t v) { return htonl(v); }
WINAPI uint16_t s_htons(uint16_t v) { return htons(v); }
WINAPI uint32_t s_ntohl(uint32_t v) { return ntohl(v); }
WINAPI uint16_t s_ntohs(uint16_t v) { return ntohs(v); }
WINAPI int s_gethostname(char *buf, int n) { return gethostname(buf, (size_t)n) ? -1 : 0; }
WINAPI int s___WSAFDIsSet(uintptr_t s, void *set) { (void)s; (void)set; return 0; }

// Everything that would touch the network: fail with WSAENETDOWN.
WINAPI intptr_t s_net_fail(void) { wsa_error = WSAENETDOWN; return -1; }
WINAPI void *s_net_fail_ptr(void) { wsa_error = WSAENETDOWN; return NULL; }
WINAPI int s_getaddrinfo(const char *n, const char *s, const void *h, void **res) { (void)n; (void)s; (void)h; *res = NULL; return 11001; }   // WSAHOST_NOT_FOUND
WINAPI void s_freeaddrinfo(void *ai) { (void)ai; }
WINAPI int s_inet_pton(int af, const char *src, void *dst) { return inet_pton(af == 23 ? AF_INET6 : af, src, dst); }
WINAPI const char *s_inet_ntop(int af, const void *src, char *dst, size_t n) { return inet_ntop(af == 23 ? AF_INET6 : af, src, dst, (socklen_t)n); }

// ---- BSTR -------------------------------------------------------------------------------
WINAPI WCHAR *s_SysAllocStringLen(const WCHAR *s, uint32_t len) {
    uint8_t *p = malloc(4 + (size_t)len * 2 + 2);
    *(uint32_t *)p = len * 2;
    WCHAR *b = (WCHAR *)(p + 4);
    if (s) memcpy(b, s, (size_t)len * 2); else memset(b, 0, (size_t)len * 2);
    b[len] = 0;
    return b;
}
WINAPI void s_SysFreeString(WCHAR *b) { if (b) free((uint8_t *)b - 4); }
WINAPI uint32_t s_SysStringLen(WCHAR *b) { return b ? *(uint32_t *)((uint8_t *)b - 4) / 2 : 0; }
