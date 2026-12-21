#ifndef FSA_WEB_HOST_H
#define FSA_WEB_HOST_H
#include "web_contract.h"
#include <string.h>

#define FSA_WEB_HOST_PORT 8767u
#define FSA_WEB_READY_TIMEOUT_MS 3000u
#define FSA_WEB_READY_INTERVAL_MS 100u

typedef enum {
    FSA_WEB_ROUTE_HOME = 0,
    FSA_WEB_ROUTE_CONFIG = 1
} FSA_WebRoute;

typedef enum {
    FSA_WEB_WAIT_READY = 0,
    FSA_WEB_WAIT_TIMEOUT = 1,
    FSA_WEB_WAIT_CANCELLED = 2,
    FSA_WEB_WAIT_EXITED = 3
} FSA_WebWaitResult;

static inline const wchar_t *fsa_web_route_url(FSA_WebRoute route) {
    return route == FSA_WEB_ROUTE_CONFIG
        ? L"http://127.0.0.1:8767/configuration.html"
        : L"http://127.0.0.1:8767/";
}

typedef int (*FSA_WebProbeFn)(void *context);
typedef int (*FSA_WebCheckFn)(void *context);
typedef void (*FSA_WebSleepFn)(void *context, unsigned ms);
typedef ULONGLONG (*FSA_WebNowFn)(void *context);

static inline FSA_WebWaitResult fsa_web_wait_ready(
    FSA_WebProbeFn probe, void *probe_ctx,
    FSA_WebCheckFn is_cancelled, void *cancel_ctx,
    FSA_WebCheckFn is_exited, void *exit_ctx,
    FSA_WebSleepFn sleep_fn, void *sleep_ctx,
    FSA_WebNowFn now_fn, void *now_ctx,
    unsigned timeout_ms, unsigned interval_ms
) {
    if(!probe || !now_fn)return FSA_WEB_WAIT_TIMEOUT;
    if(interval_ms == 0)interval_ms = 1u;
    ULONGLONG start = now_fn(now_ctx);
    for(;;) {
        if(is_cancelled && is_cancelled(cancel_ctx))return FSA_WEB_WAIT_CANCELLED;
        if(probe(probe_ctx))return FSA_WEB_WAIT_READY;
        if(is_exited && is_exited(exit_ctx))return FSA_WEB_WAIT_EXITED;
        ULONGLONG elapsed = now_fn(now_ctx) - start;
        if(elapsed >= (ULONGLONG)timeout_ms)return FSA_WEB_WAIT_TIMEOUT;
        unsigned remaining = (unsigned)((ULONGLONG)timeout_ms - elapsed);
        unsigned step = remaining < interval_ms ? remaining : interval_ms;
        if(sleep_fn)sleep_fn(sleep_ctx, step);
    }
}

typedef struct FSA_SockAddrIn {
    short sin_family;
    unsigned short sin_port;
    unsigned int sin_addr;
    char sin_zero[8];
} FSA_SockAddrIn;

typedef struct FSA_FdSet {
    unsigned int fd_count;
    UINT_PTR fd_array[64];
} FSA_FdSet;

typedef struct FSA_TimeVal {
    long tv_sec;
    long tv_usec;
} FSA_TimeVal;

static inline int fsa_web_probe_port(unsigned short port, unsigned timeout_ms) {
    HMODULE ws2 = LoadLibraryW(L"ws2_32.dll");
    if(!ws2)return 0;
    typedef int (WINAPI *FnWSAStartup)(WORD, void *);
    typedef int (WINAPI *FnWSACleanup)(void);
    typedef int (WINAPI *FnWSAGetLastError)(void);
    typedef UINT_PTR (WINAPI *FnSocket)(int, int, int);
    typedef int (WINAPI *FnIoctlSocket)(UINT_PTR, long, unsigned long *);
    typedef int (WINAPI *FnConnect)(UINT_PTR, const void *, int);
    typedef int (WINAPI *FnSelect)(int, FSA_FdSet *, FSA_FdSet *, FSA_FdSet *, const FSA_TimeVal *);
    typedef int (WINAPI *FnGetSockOpt)(UINT_PTR, int, int, char *, int *);
    typedef int (WINAPI *FnCloseSocket)(UINT_PTR);

    FnWSAStartup pWSAStartup = NULL;
    FnWSACleanup pWSACleanup = NULL;
    FnWSAGetLastError pWSAGetLastError = NULL;
    FnSocket pSocket = NULL;
    FnIoctlSocket pIoctlSocket = NULL;
    FnConnect pConnect = NULL;
    FnSelect pSelect = NULL;
    FnGetSockOpt pGetSockOpt = NULL;
    FnCloseSocket pCloseSocket = NULL;

    FARPROC proc;
    proc = GetProcAddress(ws2, "WSAStartup"); memcpy(&pWSAStartup, &proc, sizeof(proc));
    proc = GetProcAddress(ws2, "WSACleanup"); memcpy(&pWSACleanup, &proc, sizeof(proc));
    proc = GetProcAddress(ws2, "WSAGetLastError"); memcpy(&pWSAGetLastError, &proc, sizeof(proc));
    proc = GetProcAddress(ws2, "socket"); memcpy(&pSocket, &proc, sizeof(proc));
    proc = GetProcAddress(ws2, "ioctlsocket"); memcpy(&pIoctlSocket, &proc, sizeof(proc));
    proc = GetProcAddress(ws2, "connect"); memcpy(&pConnect, &proc, sizeof(proc));
    proc = GetProcAddress(ws2, "select"); memcpy(&pSelect, &proc, sizeof(proc));
    proc = GetProcAddress(ws2, "getsockopt"); memcpy(&pGetSockOpt, &proc, sizeof(proc));
    proc = GetProcAddress(ws2, "closesocket"); memcpy(&pCloseSocket, &proc, sizeof(proc));

    if(!pWSAStartup || !pWSACleanup || !pWSAGetLastError || !pSocket || !pIoctlSocket ||
       !pConnect || !pSelect || !pGetSockOpt || !pCloseSocket) {
        FreeLibrary(ws2);
        return 0;
    }

    unsigned char wsa_data[512];
    if(pWSAStartup(0x0202u, wsa_data) != 0) {
        FreeLibrary(ws2);
        return 0;
    }

    int ready = 0;
    UINT_PTR sock = pSocket(2 /* AF_INET */, 1 /* SOCK_STREAM */, 6 /* IPPROTO_TCP */);
    if(sock != (UINT_PTR)(~(UINT_PTR)0)) {
        unsigned long nonblock = 1;
        if(pIoctlSocket(sock, (long)0x8004667Eu /* FIONBIO */, &nonblock) == 0) {
            FSA_SockAddrIn addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = 2; /* AF_INET */
            addr.sin_port = (unsigned short)(((port & 0xFFu) << 8) | ((port >> 8) & 0xFFu));
            addr.sin_addr = 0x0100007Fu; /* 127.0.0.1 in network byte order */
            int rc = pConnect(sock, &addr, (int)sizeof(addr));
            if(rc == 0) {
                ready = 1;
            } else {
                int err = pWSAGetLastError();
                if(err == 10035 /* WSAEWOULDBLOCK */ || err == 10036 /* WSAEINPROGRESS */) {
                    FSA_FdSet wfds, efds;
                    wfds.fd_count = 1; wfds.fd_array[0] = sock;
                    efds.fd_count = 1; efds.fd_array[0] = sock;
                    FSA_TimeVal tv;
                    tv.tv_sec = (long)(timeout_ms / 1000u);
                    tv.tv_usec = (long)((timeout_ms % 1000u) * 1000u);
                    if(pSelect(0, NULL, &wfds, &efds, &tv) > 0 && wfds.fd_count > 0) {
                        int so_err = -1;
                        int opt_len = (int)sizeof(so_err);
                        if(pGetSockOpt(sock, 0xFFFF /* SOL_SOCKET */, 0x1007 /* SO_ERROR */, (char *)&so_err, &opt_len) == 0 && so_err == 0) {
                            ready = 1;
                        }
                    }
                }
            }
        }
        pCloseSocket(sock);
    }

    pWSACleanup();
    FreeLibrary(ws2);
    return ready;
}

static inline BOOL fsa_web_spawn(const wchar_t *exe,wchar_t *command,PROCESS_INFORMATION *child,DWORD *stage) {
    *stage=1;
    STARTUPINFOW startup={.cb=sizeof(startup)};
    startup.lpDesktop=L"winsta0\\default";
    HANDLE own=NULL;TOKEN_ELEVATION elevation={0};DWORD length=0;
    if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&own))return FALSE;
    *stage=2;BOOL queried=GetTokenInformation(own,TokenElevation,&elevation,sizeof(elevation),&length);CloseHandle(own);
    if(!queried)return FALSE;
    if(!elevation.TokenIsElevated){*stage=3;return CreateProcessW(exe,command,NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,NULL,&startup,child);}
    /* The HTTP service must not inherit FSA's administrator token. */
    DWORD pid=0;GetWindowThreadProcessId(GetShellWindow(),&pid);
    *stage=4;HANDLE shell=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid),token=NULL,primary=NULL;
    BOOL result=FALSE;
    if(shell){
        *stage=5;
        if(OpenProcessToken(shell,TOKEN_QUERY|TOKEN_DUPLICATE,&token)){
            *stage=6;
            if(DuplicateTokenEx(token,MAXIMUM_ALLOWED,NULL,SecurityImpersonation,TokenPrimary,&primary)){
                *stage=7;result=CreateProcessWithTokenW(primary,0,exe,command,CREATE_NO_WINDOW,NULL,NULL,&startup,child);
            }
        }
    }
    DWORD error=GetLastError();
    if(primary)CloseHandle(primary);if(token)CloseHandle(token);if(shell)CloseHandle(shell);
    SetLastError(error);
    return result;
}
#endif
