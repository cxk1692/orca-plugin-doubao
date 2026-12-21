#if !defined(_WIN32)
#define _DARWIN_C_SOURCE 1
#endif

#if defined(_WIN32)
#include <windows.h>
#include <winternl.h>
#include <tlhelp32.h>
#include <direct.h>
#else
#include <pthread.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <time.h>
extern char **environ;
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>

/* Orca <-> Doubao ACP shim
 *  - answers Orca's "--version" probe (Kimi chats need >= 2.5.0)
 *  - relays stdin/stdout to `doubao.exe acp serve` over its own pipes
 *  - Orca sets permissions through session/set_config_option(configId="mode");
 *    Doubao only implements the standard ACP session/set_mode. For those
 *    requests the shim answers Orca itself (valid configOptions payload) and
 *    forwards the equivalent set_mode to Doubao, swallowing its reply.
 *  - logs both directions to a "logs" folder beside the shim
 *  - resolves the Doubao CLI from %LOCALAPPDATA%\doubao_cli\app\current on
 *    Windows, or ~/Library/Application Support/doubao_cli/app/current on macOS
 *
 *  Watchdog (this revision): the CLI occasionally stops answering mid-turn and
 *  Orca would then sit on "sending" forever with no error. The shim now
 *    * warns into the chat when a prompt has produced nothing for WARN ms,
 *    * answers the pending request with a JSON-RPC error at ABORT ms, so Orca
 *      paints a real failure instead of hanging, and
 *    * when the child process dies it fails every pending request and respawns
 *      the CLI, so the next turn works without restarting Orca.
 *  Thresholds come from doubao-acp-watchdog.txt beside the shim, or from
 *  DOUBAO_ACP_WARN_MS / DOUBAO_ACP_ABORT_MS / DOUBAO_ACP_REQUEST_MS.
 */

/* ---------- platform compatibility layer ----------
 * Windows keeps its Win32 primitives; macOS/Linux use pthread + POSIX. The
 * relay logic below talks only to this thin layer so both builds share one
 * protocol implementation. */
#if defined(_WIN32)
typedef wchar_t path_char;
typedef HANDLE plat_fd;
typedef HANDLE plat_proc;
typedef HANDLE plat_event;
typedef CRITICAL_SECTION plat_lock_t;
#define PATH_CAP MAX_PATH
#define PATH_LIT(s) L##s
#define PLAT_FD_INVALID NULL
#define PLAT_PROC_INVALID NULL
#define path_format _snwprintf
#define THREAD_RET DWORD WINAPI
#define THREAD_ARG LPVOID

static void plat_lock_init(plat_lock_t *l) { InitializeCriticalSection(l); }
static void plat_lock_enter(plat_lock_t *l) { EnterCriticalSection(l); }
static void plat_lock_leave(plat_lock_t *l) { LeaveCriticalSection(l); }
static int plat_last_error(void) { return (int)GetLastError(); }

static ULONGLONG plat_now_ms(void) { return GetTickCount64(); }
static void plat_sleep_ms(int ms) { Sleep((DWORD)ms); }

static void plat_event_init(plat_event *e) { *e = CreateEventW(NULL, FALSE, FALSE, NULL); }
static void plat_event_set(plat_event *e) { if (*e) SetEvent(*e); }
static void plat_event_wait(plat_event *e, int ms) { if (*e) WaitForSingleObject(*e, (DWORD)ms); }

static int fd_valid(plat_fd fd) { return fd != NULL; }
static int read_fd(plat_fd fd, void *buf, int cap) {
    DWORD n = 0;
    if (!ReadFile(fd, buf, (DWORD)cap, &n, NULL)) return -1;
    return (int)n;
}
static int write_all(plat_fd fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        DWORD w = 0;
        if (!WriteFile(fd, buf + off, (DWORD)(len - off), &w, NULL)) return 0;
        if (w == 0) return 0;
        off += w;
    }
    return 1;
}
static plat_fd plat_stdin_fd(void) { return GetStdHandle(STD_INPUT_HANDLE); }
static plat_fd plat_stdout_fd(void) { return GetStdHandle(STD_OUTPUT_HANDLE); }

#else /* macOS / POSIX */

typedef int32_t LONG;
typedef uint64_t ULONGLONG;
typedef uint32_t DWORD;
typedef char path_char;
typedef int plat_fd;
typedef pid_t plat_proc;
#define PATH_CAP PATH_MAX
#define MAX_PATH PATH_MAX
#define PATH_LIT(s) s
#define PLAT_FD_INVALID (-1)
#define PLAT_PROC_INVALID ((pid_t)0)
#define path_format snprintf
#define THREAD_RET void *
#define THREAD_ARG void *

typedef pthread_mutex_t plat_lock_t;

/* Recursive on purpose: the full-log rotation path re-enters gLogLock. */
static void plat_lock_init(plat_lock_t *l) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(l, &attr);
    pthread_mutexattr_destroy(&attr);
}
static void plat_lock_enter(plat_lock_t *l) { pthread_mutex_lock(l); }
static void plat_lock_leave(plat_lock_t *l) { pthread_mutex_unlock(l); }
static int plat_last_error(void) { return errno; }

/* Windows Interlocked* names keep the shared relay code single-source. */
static LONG InterlockedExchange(volatile LONG *p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG exchange, LONG comparand) {
    LONG expected = comparand;
    __atomic_compare_exchange_n(p, &expected, exchange, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static LONG InterlockedIncrement(volatile LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedDecrement(volatile LONG *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }

static ULONGLONG plat_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (ULONGLONG)ts.tv_sec * 1000ULL + (ULONGLONG)(ts.tv_nsec / 1000000L);
}
static void plat_sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int signaled;
} plat_event;
static void plat_event_init(plat_event *e) {
    pthread_mutex_init(&e->mu, NULL);
    pthread_cond_init(&e->cv, NULL);
    e->signaled = 0;
}
/* Sticky flag: a SetEvent between the queue check and the wait is not lost. */
static void plat_event_set(plat_event *e) {
    pthread_mutex_lock(&e->mu);
    e->signaled = 1;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
}
static void plat_event_wait(plat_event *e, int ms) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) { plat_sleep_ms(ms); return; }
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&e->mu);
    while (!e->signaled) {
        if (pthread_cond_timedwait(&e->cv, &e->mu, &ts) == ETIMEDOUT) break;
    }
    e->signaled = 0;
    pthread_mutex_unlock(&e->mu);
}

static int fd_valid(plat_fd fd) { return fd >= 0; }
static int read_fd(plat_fd fd, void *buf, int cap) {
    for (;;) {
        ssize_t n = read(fd, buf, (size_t)cap);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        return (int)n;
    }
}
static int write_all(plat_fd fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (n == 0) return 0;
        off += (size_t)n;
    }
    return 1;
}
static plat_fd plat_stdin_fd(void) { return STDIN_FILENO; }
static plat_fd plat_stdout_fd(void) { return STDOUT_FILENO; }

/* Detached threads: the relay cannot join them, so count them instead and
   give every thread up to a second to leave before the process exits. */
static volatile LONG gThreadsActive = 0;
typedef struct { THREAD_RET (*fn)(THREAD_ARG); } ThreadStart;
static void *thread_trampoline(void *arg) {
    ThreadStart *start = (ThreadStart *)arg;
    THREAD_RET (*fn)(THREAD_ARG) = start->fn;
    free(start);
    InterlockedIncrement(&gThreadsActive);
    fn(NULL);
    InterlockedDecrement(&gThreadsActive);
    return NULL;
}
static int start_thread(THREAD_RET (*fn)(THREAD_ARG)) {
    ThreadStart *start = (ThreadStart *)malloc(sizeof(ThreadStart));
    if (!start) return 0;
    start->fn = fn;
    pthread_t tid;
    if (pthread_create(&tid, NULL, thread_trampoline, start) != 0) {
        free(start);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

#endif

/* ---------- path / stream / clock helpers ---------- */
#if defined(_WIN32)
static void join_path(path_char *out, size_t cap, const path_char *dir, const path_char *name) {
    _snwprintf(out, cap, L"%s\\%s", dir, name);
}
static FILE *path_fopen(const path_char *path, const path_char *mode) { return _wfopen(path, mode); }
static int path_file_size(const path_char *path, long long *size) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) return 0;
    *size = ((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    return 1;
}
static int path_rename_replace(const path_char *from, const path_char *to) {
    return MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING) ? 1 : 0;
}
static int path_delete(const path_char *path) { return DeleteFileW(path) ? 1 : 0; }
static int path_mkdir_ok(const path_char *path) { return _wmkdir(path) == 0 || errno == EEXIST; }
static int stream_seek(FILE *f, long long off, int whence) { return _fseeki64(f, off, whence) == 0; }
static long long stream_tell(FILE *f) { return _ftelli64(f); }
static void local_stamp(int *year, int *mon, int *day, int *hour, int *minute, int *second, int *milli) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    *year = st.wYear; *mon = st.wMonth; *day = st.wDay;
    *hour = st.wHour; *minute = st.wMinute; *second = st.wSecond; *milli = st.wMilliseconds;
}
#else
static void join_path(path_char *out, size_t cap, const path_char *dir, const path_char *name) {
    snprintf(out, cap, "%s/%s", dir, name);
}
static FILE *path_fopen(const path_char *path, const path_char *mode) { return fopen(path, mode); }
static int path_file_size(const path_char *path, long long *size) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    *size = (long long)st.st_size;
    return 1;
}
static int path_rename_replace(const path_char *from, const path_char *to) { return rename(from, to) == 0; }
static int path_delete(const path_char *path) { return unlink(path) == 0; }
static int path_mkdir_ok(const path_char *path) { return mkdir(path, 0755) == 0 || errno == EEXIST; }
static int stream_seek(FILE *f, long long off, int whence) { return fseeko(f, (off_t)off, whence) == 0; }
static long long stream_tell(FILE *f) { return (long long)ftello(f); }
static void local_stamp(int *year, int *mon, int *day, int *hour, int *minute, int *second, int *milli) {
    struct timeval tv;
    struct tm tmv;
    time_t sec;
    gettimeofday(&tv, NULL);
    sec = tv.tv_sec;
    localtime_r(&sec, &tmv);
    *year = tmv.tm_year + 1900; *mon = tmv.tm_mon + 1; *day = tmv.tm_mday;
    *hour = tmv.tm_hour; *minute = tmv.tm_min; *second = tmv.tm_sec;
    *milli = (int)(tv.tv_usec / 1000);
}
/* UTF-8 path of the running shim; falls back to argv[0] when dyld fails. */
static int self_exe_path(char *out, size_t cap) {
    char raw[PATH_MAX];
    uint32_t size = (uint32_t)sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0) return 0;
    char resolved[PATH_MAX];
    if (realpath(raw, resolved) != NULL) snprintf(out, cap, "%s", resolved);
    else snprintf(out, cap, "%s", raw);
    return 1;
}
/* gLastChildTick is written by reader threads and read by the watchdog. */
static ULONGLONG tick_load(volatile ULONGLONG *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void tick_store(volatile ULONGLONG *p, ULONGLONG v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
#endif
#if defined(_WIN32)
static ULONGLONG tick_load(volatile ULONGLONG *p) { return *p; }
static void tick_store(volatile ULONGLONG *p, ULONGLONG v) { *p = v; }
#endif

#define LINE_CAP (512 * 1024)
#define QUEUE_CAP 512
#define PENDING_CAP 128
#define RESTART_LIMIT 3
#define FAST_DEATH_LIMIT 3

static FILE *gLogIn, *gLogOut;
/* Full JSON-RPC chat payloads are opt-in (DOUBAO_ACP_LOG_FULL=1). Default off:
   only watchdog metadata goes to shim.log. When on, each traffic log is capped
   and rotated (current + one .1 archive) so it can never grow unbounded. */
static int gFullLog = 0;
static path_char gInPath[PATH_CAP * 2] = {0};
static path_char gOutPath[PATH_CAP * 2] = {0};
#define LOG_CAP_BYTES (8 * 1024 * 1024)
static char gConfigOptions[8192] = "[]";
/* Model ids the CLI itself advertised. A bot can carry a model id from another
   agent (a Codex id picked in the model chip lands in a Kimi bot), and Doubao
   answers that with "Invalid params: Unknown model", which Orca shows as
   "Kimi didn't accept this message". Keep the CLI's list to catch it here. */
#define MODEL_ID_CAP 64
#define MODEL_ID_LEN 96
static char gModelIds[MODEL_ID_CAP][MODEL_ID_LEN];
static int gModelCount = 0;
/* Model-setting requests we forwarded to the CLI. If the CLI still answers
   "Unknown model" (an id it advertised but refuses for this account), the
   reply is turned into a success so the turn is not lost. kind: 1 =
   session/set_config_option(model), 2 = session/set_model. */
#define MODEL_REQ_CAP 16
static struct { char id[64]; int kind; } gModelReq[MODEL_REQ_CAP];
/* Orca's launch permission mode. Doubao advertises ACP modes, while Orca compares
   its own full-access/auto/ask value against the child's currentModeId. Advertise
   the Orca value so a Kimi chat is not evicted as "outgrown" on its first message. */
static char gMode[32] = "auto";
static char gSessionId[128] = "";
static char gCwd[512] = "";
/* Transparent prompt recovery: the shared CLI service occasionally disconnects
   and restarts, dropping its in-memory live sessions. The next session/prompt
   then fails -32002 (sessionNotFound) even though the local record survives.
   We stash the last prompt and, on that error, re-load the session and retry the
   prompt under internal ids, rewriting the final reply back to Orca's id. */
static char *gLastPromptLine = NULL;
static char gLastPromptId[64] = "";
static int gRecStage = 0;            /* 0 idle, 1 awaiting reload, 2 awaiting retry */
static char gRecOrcaId[64] = "";
static char gRecSid[128] = "";
static char *gRecPrompt = NULL;
#define REC_LOAD_ID  "9960001"
#define REC_RETRY_ID "9960002"
static int gSynthetic = 0;
static volatile LONG gSyntheticConfigReply = 0;
static path_char gLogDir[PATH_CAP] = {0};
#if defined(_WIN32)
/* Plugin-managed root (%LOCALAPPDATA% override) for the active CLI account
   profile. Read once at startup; switching accounts restarts the shim. */
static wchar_t gActiveAccountRoot[PATH_CAP] = {0};
#endif

/* Effort value written by the panel (auto = leave it alone). Re-read before
   every prompt, so a change takes effect on the next turn. */
static char gEffortFile[MAX_PATH] = "";
/* The panel updates this non-secret generation marker before an account
   switch. Existing shims then exit and stop only their own CLI child, so an
   old conversation cannot silently continue under the new account. */
static char gAccountGenerationFile[MAX_PATH] = "";
static char gAccountGeneration[128] = "";
static int account_generation_changed(void);

static plat_lock_t gOutLock;   /* serialises writes to Orca's stdout */
static plat_lock_t gLogLock;   /* serialises traffic-log writes + rotation */
static plat_lock_t gStateLock; /* child handles, pending table, queue */
static plat_fd gChildIn = PLAT_FD_INVALID, gChildOut = PLAT_FD_INVALID;
static plat_proc gChildProc = PLAT_PROC_INVALID;
static LONG gChildGen = 0;
#if !defined(_WIN32)
/* waitpid() must run once per pid: re-waiting a reaped pid can hit a reused pid. */
static int gChildExited = 1;
static int gChildExitCode = 0;
#endif
static volatile ULONGLONG gLastChildTick = 0;
static volatile LONG gExit = 0;
static int gRestarts = 0;
static volatile LONG gFastDeaths = 0;
static volatile LONG gBridgeDown = 0;
static ULONGLONG gSpawnTick = 0;
static const char *gBridgeMsg = "豆包 CLI 无法启动，桥接已暂停自动重启。";
static char gBridgeMsgBuf[640];
static ULONGLONG gBridgeRetryTick = 0;
static volatile LONG gChildInitializing = 0;
static volatile LONG gChildReady = 0;
static volatile LONG gChildHandshaked = 0;
/* Byte offset where the current child's stderr begins. Model-fallback checks
   must not mistake a stale error from an older process for this launch. */
static long long gSpawnErrOffset = 0;
/* Warn only by default: a long-running tool (a build, a test run) is silent on
   stdout too, and the shim cannot tell that apart from a hang, so it must not
   kill the turn on its own. abort=0 disables the kill; set abort=NNN to re-enable. */
static DWORD gWarnMs = 180000, gAbortMs = 0, gReqMs = 30000;
/* Tool calls in flight. While > 0 the CLI is legitimately quiet, so the warn
   threshold is doubled instead of firing at the plain idle time. */
static volatile LONG gToolBusy = 0;
/* Do not pin an account-specific model id: model ids differ by account and a
   stale id makes the CLI exit before ACP initialize. A model file or env var
   remains an explicit override; "-" leaves selection to Doubao. */
static char gModel[80] = "";
static volatile LONG gModelFallbackTried = 0;

typedef struct {
    char id[64];
    char method[80];
    ULONGLONG start;
    int warned;
    int used;
} Pending;
static Pending gPending[PENDING_CAP];

typedef struct QNode {
    char *line;
    struct QNode *next;
} QNode;

static void copy_bounded(char *dest, size_t cap, const char *source) {
    if (!dest || cap == 0) return;
    if (!source) source = "";
    size_t len = strlen(source);
    if (len >= cap) len = cap - 1;
    memcpy(dest, source, len);
    dest[len] = 0;
}

static int append_bounded(char *dest, size_t cap, const char *suffix) {
    size_t used = strlen(dest);
    size_t extra = strlen(suffix);
    if (used >= cap || extra >= cap - used) return 0;
    memcpy(dest + used, suffix, extra + 1);
    return 1;
}
static QNode *gQHead = NULL, *gQTail = NULL;
static int gQCount = 0;
static plat_event gQEvent;

#if defined(_WIN32)
static int child_alive(void) {
    plat_proc proc;
    plat_lock_enter(&gStateLock); proc = gChildProc; plat_lock_leave(&gStateLock);
    return proc != PLAT_PROC_INVALID && WaitForSingleObject(proc, 0) != WAIT_OBJECT_0;
}
static int child_exit_status(int *code) {
    plat_proc proc;
    plat_lock_enter(&gStateLock); proc = gChildProc; plat_lock_leave(&gStateLock);
    if (proc == PLAT_PROC_INVALID) return 0;
    if (WaitForSingleObject(proc, 0) != WAIT_OBJECT_0) return 0;
    DWORD c = 0;
    if (!GetExitCodeProcess(proc, &c)) return 0;
    if (code) *code = (int)c;
    return 1;
}
static void child_invalidate(void) {
    plat_lock_enter(&gStateLock);
    gChildProc = PLAT_PROC_INVALID;
    plat_lock_leave(&gStateLock);
}
#else
/* Reap at most once: waitpid() on an already collected pid could target a
   reused pid, and a later kill() would then hit an innocent process. */
static void child_poll_locked(void) {
    if (gChildExited || gChildProc == PLAT_PROC_INVALID) return;
    int status = 0;
    pid_t r = waitpid(gChildProc, &status, WNOHANG);
    if (r == gChildProc) {
        gChildExited = 1;
        if (WIFEXITED(status)) gChildExitCode = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) gChildExitCode = 128 + WTERMSIG(status);
        else gChildExitCode = -1;
    } else if (r < 0 && errno != EINTR) {
        gChildExited = 1;
        gChildExitCode = -1;
    }
}
static int child_alive(void) {
    int alive;
    plat_lock_enter(&gStateLock);
    child_poll_locked();
    alive = !gChildExited && gChildProc != PLAT_PROC_INVALID;
    plat_lock_leave(&gStateLock);
    return alive;
}
static int child_exit_status(int *code) {
    int exited;
    plat_lock_enter(&gStateLock);
    child_poll_locked();
    exited = gChildExited && gChildProc != PLAT_PROC_INVALID;
    if (exited && code) *code = gChildExitCode;
    plat_lock_leave(&gStateLock);
    return exited;
}
static void child_invalidate(void) {
    plat_lock_enter(&gStateLock);
    gChildExited = 1;
    gChildProc = PLAT_PROC_INVALID;
    plat_lock_leave(&gStateLock);
}
#endif

static void init_log_dir(void) {
#if defined(_WIN32)
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n > 0) {
        wchar_t *slash = wcsrchr(exe, L'\\');
        if (slash) {
            *(slash + 1) = 0;
            _snwprintf(gLogDir, MAX_PATH, L"%slogs", exe);
            if (!path_mkdir_ok(gLogDir)) gLogDir[0] = 0;
        }
    }
    if (gLogDir[0] == 0) {
        wchar_t tmp[MAX_PATH];
        DWORD m = GetTempPathW(MAX_PATH, tmp);
        if (m > 0) {
            _snwprintf(gLogDir, MAX_PATH, L"%sdoubao-acp", tmp);
            if (!path_mkdir_ok(gLogDir)) gLogDir[0] = 0;
        }
    }
#else
    char exe[PATH_MAX];
    if (self_exe_path(exe, sizeof(exe))) {
        char *slash = strrchr(exe, '/');
        if (slash) {
            *(slash + 1) = 0;
            snprintf(gLogDir, PATH_CAP, "%slogs", exe);
            if (!path_mkdir_ok(gLogDir)) gLogDir[0] = 0;
        }
    }
    if (gLogDir[0] == 0) {
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !tmp[0]) tmp = "/tmp";
        size_t len = strlen(tmp);
        snprintf(gLogDir, PATH_CAP, "%s%sdoubao-acp", tmp, (len > 0 && tmp[len - 1] == '/') ? "" : "/");
        if (!path_mkdir_ok(gLogDir)) gLogDir[0] = 0;
    }
#endif
}

/* Rotate path -> path.1 once it exceeds cap, so no log grows unbounded. */
static int rotate_if_big(const path_char *path, long long cap) {
    long long size = 0;
    if (!path_file_size(path, &size) || size < cap) return 0;
    path_char old[PATH_CAP * 2];
    path_format(old, PATH_CAP * 2, PATH_LIT("%s.1"), path);
    path_delete(old);
    path_rename_replace(path, old);
    return 1;
}

/* Reopen the opt-in traffic logs after rotation (called from the watchdog).
   gLogLock is already held by the caller: do not re-enter it here. */
static void cap_full_logs(void) {
    if (!gFullLog) return;
    plat_lock_enter(&gLogLock);
    if (gInPath[0] && rotate_if_big(gInPath, LOG_CAP_BYTES)) {
        if (gLogIn) fclose(gLogIn);
        gLogIn = path_fopen(gInPath, PATH_LIT("ab"));
    }
    if (gOutPath[0] && rotate_if_big(gOutPath, LOG_CAP_BYTES)) {
        if (gLogOut) fclose(gLogOut);
        gLogOut = path_fopen(gOutPath, PATH_LIT("ab"));
    }
    plat_lock_leave(&gLogLock);
}

static void note(const char *msg) {
    if (gLogDir[0] == 0) return;
    path_char path[PATH_CAP];
    join_path(path, PATH_CAP, gLogDir, PATH_LIT("shim.log"));
    rotate_if_big(path, LOG_CAP_BYTES);
    FILE *f = path_fopen(path, PATH_LIT("ab"));
    if (!f) return;
    int year, mon, day, hour, minute, second, milli;
    local_stamp(&year, &mon, &day, &hour, &minute, &second, &milli);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d.%03d  %s\n",
            year, mon, day, hour, minute, second, milli, msg);
    fclose(f);
}

static int has_flag(int argc, char **argv, const char *flag) {
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], flag) == 0) return 1;
    return 0;
}

static const char *json_string(const char *line, const char *key, char *out, size_t cap) {
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *pos = strstr(line, needle);
    if (!pos) return NULL;
    pos += strlen(needle);
    while (*pos == ' ' || *pos == '\t' || *pos == '\r' || *pos == '\n') pos++;
    if (*pos != ':') return NULL;
    pos++;
    while (*pos == ' ' || *pos == '\t' || *pos == '\r' || *pos == '\n') pos++;
    if (*pos != '"') return NULL;
    pos++;
    size_t i = 0;
    while (pos[i] && pos[i] != '"' && i < cap - 1) { out[i] = pos[i]; i++; }
    out[i] = 0;
    return out;
}

/* none / minimal / low / medium / high / xhigh / max */
static int effort_rank(const char *value) {
    if (!value) return -1;
    if (strcmp(value, "none") == 0) return 0;
    if (strcmp(value, "minimal") == 0) return 1;
    if (strcmp(value, "low") == 0) return 2;
    if (strcmp(value, "medium") == 0) return 3;
    if (strcmp(value, "high") == 0) return 4;
    if (strcmp(value, "xhigh") == 0) return 5;
    if (strcmp(value, "max") == 0) return 6;
    return -1;
}

static void init_effort_file(void) {
#if defined(_WIN32)
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (n == 0) return;
    char *slash = strrchr(exe, '\\');
    if (!slash) return;
    *(slash + 1) = 0;
    copy_bounded(gEffortFile, sizeof(gEffortFile), exe);
    if (!append_bounded(gEffortFile, sizeof(gEffortFile), "doubao-acp-effort.txt")) gEffortFile[0] = 0;
#else
    char exe[PATH_MAX];
    if (!self_exe_path(exe, sizeof(exe))) return;
    char *slash = strrchr(exe, '/');
    if (!slash) return;
    *(slash + 1) = 0;
    copy_bounded(gEffortFile, sizeof(gEffortFile), exe);
    if (!append_bounded(gEffortFile, sizeof(gEffortFile), "doubao-acp-effort.txt")) gEffortFile[0] = 0;
#endif
}

static void read_effort_file(char *out, size_t cap) {
    out[0] = 0;
    if (gEffortFile[0] == 0) return;
    FILE *f = fopen(gEffortFile, "rb");
    if (!f) return;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = 0;
    size_t start = 0;
    while (out[start] == ' ' || out[start] == '\t' || out[start] == '\r' || out[start] == '\n') start++;
    size_t end = strlen(out);
    while (end > start && (out[end - 1] == ' ' || out[end - 1] == '\t' || out[end - 1] == '\r' || out[end - 1] == '\n')) end--;
    memmove(out, out + start, end - start);
    out[end - start] = 0;
    for (size_t i = 0; out[i]; i++) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] += 32;
    }
}

/* Remember the effort Orca's native model picker sent, so the next prompt
   reuses that level instead of a stale panel value. */
static void write_effort_file(const char *value) {
    if (gEffortFile[0] == 0 || !value || !value[0]) return;
    FILE *f = fopen(gEffortFile, "wb");
    if (!f) return;
    fputs(value, f);
    fputc('\n', f);
    fclose(f);
}

/* 从当前 configOptions 的 effort 项里选一个模型支持、且尽量贴近期望的档位。 */
static int pick_effort(const char *desired, char *out, size_t cap) {
    const char *eff = strstr(gConfigOptions, "\"id\":\"effort\"");
    if (!eff) return 0;
    const char *opts = strstr(eff, "\"options\":[");
    if (!opts) return 0;
    const char *end = strchr(opts, ']');
    if (!end) return 0;
    int want = effort_rank(desired);
    if (want < 0) return 0;
    int best = -1, lowest = 99;
    char bestv[32] = "", lowv[32] = "";
    const char *p = opts;
    while (p < end) {
        const char *q = strstr(p, "\"value\":\"");
        if (!q || q >= end) break;
        q += 9; /* strlen("\"value\":\"") */
        char v[32];
        int i = 0;
        while (q + i < end && q[i] != '"' && i < 31) { v[i] = q[i]; i++; }
        v[i] = 0;
        p = q + i;
        int r = effort_rank(v);
        if (r < 0) continue;
        if (r < lowest) { lowest = r; snprintf(lowv, sizeof(lowv), "%s", v); }
        if (r <= want && r > best) { best = r; snprintf(bestv, sizeof(bestv), "%s", v); }
    }
    if (best < 0) {
        if (lowest == 99) return 0;
        snprintf(bestv, sizeof(bestv), "%s", lowv);
    }
    snprintf(out, cap, "%s", bestv);
    return 1;
}

static void enqueue_line(const char *payload);

/* 在 prompt 之前把思考强度设成面板选择的值；Auto 模型不支持的档位会退到最高可用档。 */
static void apply_effort(void) {
    char desired[32], target[32], current[32] = "";
    read_effort_file(desired, sizeof(desired));
    if (desired[0] == 0 || strcmp(desired, "auto") == 0) return;
    if (!pick_effort(desired, target, sizeof(target))) return;
    const char *eff = strstr(gConfigOptions, "\"id\":\"effort\"");
    if (eff && json_string(eff, "currentValue", current, sizeof(current)) && strcmp(current, target) == 0) return;
    if (gSessionId[0] == 0) return;

    gSynthetic++;
    char forward[512];
    snprintf(forward, sizeof(forward),
             "{\"jsonrpc\":\"2.0\",\"id\":99%05d,\"method\":\"session/set_config_option\","
             "\"params\":{\"configId\":\"effort\",\"sessionId\":\"%s\",\"value\":\"%s\"}}",
             gSynthetic, gSessionId, target);
    InterlockedExchange(&gSyntheticConfigReply, 0);
    enqueue_line(forward);
    /* 等豆包把档位真正切过去再放 prompt，否则会被判 session busy */
    for (int i = 0; i < 150; i++) {
        if (InterlockedCompareExchange(&gSyntheticConfigReply, 1, 1) == 1) break;
        plat_sleep_ms(10);
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "effort -> %s", target);
    note(msg);
}

/* copy a balanced [...] starting at the '[' that follows "configOptions": */
static void capture_config_options(const char *line) {
    const char *p = strstr(line, "\"configOptions\":[");
    if (!p) return;
    p += strlen("\"configOptions\":");
    int depth = 0;
    size_t i = 0;
    for (; p[i] && i < sizeof(gConfigOptions) - 1; i++) {
        gConfigOptions[i] = p[i];
        if (p[i] == '[') depth++;
        else if (p[i] == ']') { depth--; if (depth == 0) { i++; break; } }
    }
    gConfigOptions[i] = 0;
}

/* Remember the model ids the CLI advertises in session/new or session/load. */
static void capture_models(const char *line) {
    const char *p = strstr(line, "\"availableModels\":[");
    if (!p) return;
    p += strlen("\"availableModels\":");
    int depth = 0, in_str = 0, esc = 0, n = 0;
    for (const char *q = p; *q; q++) {
        char c = *q;
        if (in_str) {
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"') in_str = 0;
            continue;
        }
        if (c == '"') {
            if (strncmp(q, "\"modelId\":\"", 11) == 0) {
                const char *v = q + 11;
                size_t k = 0;
                while (v[k] && v[k] != '"' && k < MODEL_ID_LEN - 1) k++;
                if (k && n < MODEL_ID_CAP) {
                    memcpy(gModelIds[n], v, k);
                    gModelIds[n][k] = 0;
                    n++;
                }
                q = v + k;
                continue;
            }
            in_str = 1;
            continue;
        }
        if (c == '[') depth++;
        else if (c == ']') { if (--depth == 0) break; }
    }
    if (n) gModelCount = n;
}

static int model_known(const char *id) {
    for (int i = 0; i < gModelCount; i++)
        if (strcmp(gModelIds[i], id) == 0) return 1;
    return 0;
}

static void model_req_add(const char *id, int kind) {
    if (!id || !id[0]) return;
    plat_lock_enter(&gStateLock);
    for (int i = 0; i < MODEL_REQ_CAP; i++) {
        if (!gModelReq[i].id[0]) {
            snprintf(gModelReq[i].id, sizeof(gModelReq[i].id), "%s", id);
            gModelReq[i].kind = kind;
            break;
        }
    }
    plat_lock_leave(&gStateLock);
}

static int model_req_take(const char *id) {
    int kind = 0;
    if (!id || !id[0]) return 0;
    plat_lock_enter(&gStateLock);
    for (int i = 0; i < MODEL_REQ_CAP; i++) {
        if (gModelReq[i].id[0] && strcmp(gModelReq[i].id, id) == 0) {
            kind = gModelReq[i].kind;
            gModelReq[i].id[0] = 0;
            break;
        }
    }
    plat_lock_leave(&gStateLock);
    return kind;
}

/* ---------- writes to Orca ---------- */

static void json_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 8 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
        else if (c < 0x20) { o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c); }
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

static void out_line(const char *line) {
    plat_lock_enter(&gOutLock);
    plat_fd out = plat_stdout_fd();
    int ok = write_all(out, line, strlen(line));
    if (ok) ok = write_all(out, "\n", 1);
    plat_lock_leave(&gOutLock);
    if (!ok) {
        /* Orca closed the pipe: nothing left to serve. */
        if (InterlockedExchange(&gExit, 1) == 0) note("WATCHDOG orca pipe closed, exiting");
    }
}

static void send_error(const char *id, const char *message) {
    char esc[1024], line[1600];
    json_escape(message, esc, sizeof(esc));
    /* -32603 (internal error), never -32000: ACP reserves -32000 for
       "authentication required", and Orca turns that into "Kimi isn't signed
       in" with Sign in buttons even when the real cause is a timeout. */
    snprintf(line, sizeof(line),
             "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32603,\"message\":\"%s\"}}",
             id, esc);
    out_line(line);
    plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", line); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
}

static void send_notice(const char *text) {
    if (gSessionId[0] == 0) return;
    char esc[1024], line[1600];
    json_escape(text, esc, sizeof(esc));
    snprintf(line, sizeof(line),
             "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
             "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"%s\"}}}}",
             gSessionId, esc);
    out_line(line);
}

/* ---------- pending requests ---------- */

static void pending_add(const char *id, const char *method) {
    plat_lock_enter(&gStateLock);
    int slot = -1;
    for (int i = 0; i < PENDING_CAP; i++) {
        if (!gPending[i].used) { slot = i; break; }
    }
    if (slot < 0) slot = 0; /* full: recycle oldest slot */
    gPending[slot].used = 1;
    gPending[slot].warned = 0;
    gPending[slot].start = plat_now_ms();
    copy_bounded(gPending[slot].id, sizeof(gPending[slot].id), id);
    copy_bounded(gPending[slot].method, sizeof(gPending[slot].method), method ? method : "");
    plat_lock_leave(&gStateLock);
}

static void pending_done(const char *id) {
    if (!id || !id[0]) return;
    plat_lock_enter(&gStateLock);
    for (int i = 0; i < PENDING_CAP; i++) {
        if (gPending[i].used && strcmp(gPending[i].id, id) == 0) { gPending[i].used = 0; break; }
    }
    plat_lock_leave(&gStateLock);
}

/* Last meaningful line the CLI wrote to its own stderr, so the error we hand
   back to Orca can say *why* it died (auth_unavailable, etc.) instead of only that it did. */
static void cli_err_tail(char *out, size_t cap) {
    out[0] = 0;
    if (gLogDir[0] == 0) return;
    path_char path[PATH_CAP];
    join_path(path, PATH_CAP, gLogDir, PATH_LIT("doubao-acp.err.log"));
    FILE *f = path_fopen(path, PATH_LIT("rb"));
    if (!f) return;
    if (!stream_seek(f, 0, SEEK_END)) { fclose(f); return; }
    long long size = stream_tell(f);
    long long from = size > 1200 ? size - 1200 : 0;
    stream_seek(f, from, SEEK_SET);
    char buf[1300];
    size_t got = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[got] = 0;
    /* take the last non-empty line and flatten it */
    char *best = NULL;
    for (char *s = buf; s && *s; ) {
        char *nl = strchr(s, '\n');
        if (nl) *nl = 0;
        char *p = s;
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p) best = p;
        if (!nl) break;
        s = nl + 1;
    }
    if (!best) return;
    size_t i = 0;
    for (char *p = best; *p && i < cap - 1 && i < 180; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\r' || ch == '\n') continue;
        /* keep it valid UTF-8-ish: drop stray control bytes */
        if (ch < 0x20) { out[i++] = ' '; continue; }
        out[i++] = (char)ch;
    }
    out[i] = 0;
}

/* Like cli_err_tail(), but only inspect bytes written by the current child. */
static void current_cli_err_tail(char *out, size_t cap) {
    out[0] = 0;
    if (gLogDir[0] == 0) return;
    path_char path[PATH_CAP];
    join_path(path, PATH_CAP, gLogDir, PATH_LIT("doubao-acp.err.log"));
    FILE *f = path_fopen(path, PATH_LIT("rb"));
    if (!f) return;
    if (!stream_seek(f, 0, SEEK_END)) { fclose(f); return; }
    long long size = stream_tell(f);
    if (size <= gSpawnErrOffset) { fclose(f); return; }
    long long from = gSpawnErrOffset;
    if (size - from > 1200) from = size - 1200;
    if (!stream_seek(f, from, SEEK_SET)) { fclose(f); return; }
    char buf[1300];
    size_t got = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[got] = 0;
    char *best = NULL;
    for (char *s = buf; s && *s; ) {
        char *nl = strchr(s, '\n');
        if (nl) *nl = 0;
        char *p = s;
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p) best = p;
        if (!nl) break;
        s = nl + 1;
    }
    if (!best) return;
    size_t i = 0;
    for (char *p = best; *p && i < cap - 1 && i < 300; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\r' || ch == '\n') continue;
        if (ch < 0x20) { out[i++] = ' '; continue; }
        out[i++] = (char)ch;
    }
    out[i] = 0;
}

static int current_child_rejected_model(void) {
    char why[384];
    current_cli_err_tail(why, sizeof(why));
    if (!why[0]) return 0;
    return strstr(why, "--model") != NULL ||
           strstr(why, "不支持此模型") != NULL ||
           strstr(why, "Unknown model") != NULL ||
           strstr(why, "unknown model") != NULL ||
           strstr(why, "unsupported model") != NULL ||
           strstr(why, "Invalid model") != NULL ||
           strstr(why, "invalid model") != NULL;
}

static void disable_rejected_model(void) {
    char model[sizeof(gModel)];
    snprintf(model, sizeof(model), "%s", gModel);
    gModel[0] = 0;
    InterlockedExchange(&gModelFallbackTried, 1);
    char msg[220];
    snprintf(msg, sizeof(msg),
             "WATCHDOG configured model rejected (%s); retrying once without --model",
             model[0] ? model : "unknown");
    note(msg);
}

static void fail_all_pending(const char *message) {
    InterlockedExchange(&gToolBusy, 0);
    char ids[PENDING_CAP][64];
    int n = 0;
    plat_lock_enter(&gStateLock);
    for (int i = 0; i < PENDING_CAP; i++) {
        if (gPending[i].used) {
            copy_bounded(ids[n], sizeof(ids[n]), gPending[i].id);
            n++;
            gPending[i].used = 0;
        }
    }
    plat_lock_leave(&gStateLock);
    for (int i = 0; i < n; i++) send_error(ids[i], message);
    if (n > 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "WATCHDOG failed %d pending request(s)", n);
        note(msg);
    }
}

/* Pull the "id" of an outgoing request. Handles numbers and strings. */
static int request_id(const char *line, char *out, size_t cap) {
    const char *p = strstr(line, "\"id\":");
    if (!p) return 0;
    p += 5;
    while (*p == ' ') p++;
    int quoted = (*p == '"');
    if (quoted) p++;
    size_t i = 0;
    while (p[i] && ((quoted && p[i] != '"') || (!quoted && p[i] != ',' && p[i] != '}')) && i < cap - 1) {
        out[i] = p[i];
        i++;
    }
    out[i] = 0;
    return i > 0;
}

/* ---------- writes to the child ---------- */

static void queue_push(const char *payload) {
    char *copy = (char *)malloc(strlen(payload) + 2);
    if (!copy) return;
    sprintf(copy, "%s\n", payload);
    QNode *node = (QNode *)calloc(1, sizeof(QNode));
    if (!node) { free(copy); return; }
    node->line = copy;
    plat_lock_enter(&gStateLock);
    if (gQCount >= QUEUE_CAP) {
        /* Nothing is draining: the CLI is wedged. Drop the oldest and say so. */
        QNode *old = gQHead;
        if (old) {
            gQHead = old->next;
            if (!gQHead) gQTail = NULL;
            free(old->line);
            free(old);
            gQCount--;
        }
        note("WATCHDOG queue overflow, dropped oldest request");
    }
    if (gQTail) gQTail->next = node; else gQHead = node;
    gQTail = node;
    gQCount++;
    plat_lock_leave(&gStateLock);
    plat_event_set(&gQEvent);
}

static void enqueue_line(const char *payload) {
    if (InterlockedCompareExchange(&gBridgeDown, 1, 1) == 1) {
        char id[64];
        if (request_id(payload, id, sizeof(id))) {
            /* The child cannot be brought up (it exits right after start), so answer
               instead of queueing into a void: an explicit error beats a silent hang. */
            pending_done(id);
            send_error(id, gBridgeMsg);
            return;
        }
    }
    queue_push(payload);
}

/* returns 1 when the incoming line was fully handled here */
static int handle_orca_line(char *line) {
    if (gModelCount > 0 && strstr(line, "session/set_config_option") &&
        strstr(line, "\"configId\":\"model\"")) {
        char id[64] = "", value[128] = "";
        request_id(line, id, sizeof(id));
        json_string(line, "value", value, sizeof(value));
        if (value[0] && !model_known(value)) {
            char reply[9000], log[220];
            snprintf(reply, sizeof(reply),
                     "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"configOptions\":%s}}",
                     id[0] ? id : "1", gConfigOptions);
            out_line(reply);
            plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", reply); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
            if (id[0]) pending_done(id);
            snprintf(log, sizeof(log), "model '%.80s' is not a Doubao model, kept the current one", value);
            note(log);
            return 1;
        }
        model_req_add(id, 1);
        return 0;
    }
    if (gModelCount > 0 && strstr(line, "\"method\":\"session/set_model\"")) {
        char id[64] = "", mid[128] = "";
        request_id(line, id, sizeof(id));
        json_string(line, "modelId", mid, sizeof(mid));
        if (mid[0] && !model_known(mid)) {
            char reply[128], log[220];
            snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}",
                     id[0] ? id : "1");
            out_line(reply);
            plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", reply); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
            if (id[0]) pending_done(id);
            snprintf(log, sizeof(log), "model '%.80s' is not a Doubao model, kept the current one", mid);
            note(log);
            return 1;
        }
        model_req_add(id, 2);
        return 0;
    }
    if (strstr(line, "\"method\":\"session/delete\"")) {
        /* Forward to the official CLI. Current releases answer -32601;
           handle_child_line then falls back to {} so Orca's model-catalog
           probe still works without modifying the vendor installation. */
        char id[64] = "", sid[128] = "";
        request_id(line, id, sizeof(id));
        json_string(line, "sessionId", sid, sizeof(sid));
        if (sid[0] && strcmp(sid, gSessionId) == 0) gSessionId[0] = 0;
        if (id[0]) model_req_add(id, 3);
        note("session/delete forwarded to CLI");
        return 0;
    }
    if (strstr(line, "session/set_config_option")) {
        char config[64] = "", value[32] = "";
        json_string(line, "configId", config, sizeof(config));
        json_string(line, "value", value, sizeof(value));
        if (strcmp(config, "effort") == 0 && effort_rank(value) >= 0) {
            write_effort_file(value);
            char msg[64];
            snprintf(msg, sizeof(msg), "native effort -> %s", value);
            note(msg);
            return 0;
        }
    }

    if (strstr(line, "session/set_config_option") && strstr(line, "\"configId\":\"mode\"")) {
        char sid[128] = "", id[64] = "", value[64] = "";
        json_string(line, "sessionId", sid, sizeof(sid));
        /* Orca numbers its requests ("id":3); json_string only reads quoted
           strings, so this reply used to leave the request pending and the
           watchdog kept timing it after the turn ended. */
        request_id(line, id, sizeof(id));
        json_string(line, "value", value, sizeof(value));

        const char *mode = "default";
        if (strcmp(value, "full-access") == 0) {
            mode = "bypass_permissions";
            snprintf(gMode, sizeof(gMode), "auto");
        } else if (strcmp(value, "plan") == 0) {
            mode = "plan";
            snprintf(gMode, sizeof(gMode), "plan");
        } else if (strcmp(value, "default") == 0 || strcmp(value, "ask") == 0) {
            mode = "default";
            snprintf(gMode, sizeof(gMode), "default");
        } else {
            /* Orca's Kimi adapter maps full-access to the ACP value "auto". Doubao
               has no "auto": it must run as bypass_permissions, otherwise the CLI
               asks session/request_permission for every single command. */
            mode = "bypass_permissions";
            snprintf(gMode, sizeof(gMode), "auto");
        }
        /* Orca normally launches Kimi chats in full-access and its Kimi adapter
           maps that to the ACP mode "auto"; keep that value consistent. */

        gSynthetic++;
        char forward[512];
        snprintf(forward, sizeof(forward),
                 "{\"jsonrpc\":\"2.0\",\"id\":99%05d,\"method\":\"session/set_mode\","
                 "\"params\":{\"sessionId\":\"%s\",\"modeId\":\"%s\"}}",
                 gSynthetic, sid, mode);
        InterlockedExchange(&gSyntheticConfigReply, 0);
        enqueue_line(forward);
        /* Answer Orca only after Doubao really switched the mode; replying first
           makes the very next prompt land as "session busy". */
        for (int i = 0; i < 200; i++) {
            if (InterlockedCompareExchange(&gSyntheticConfigReply, 1, 1) == 1) break;
            plat_sleep_ms(10);
        }

        char replyConfig[9000];
        char modeEntry[512];
        snprintf(modeEntry, sizeof(modeEntry),
                 "{\"type\":\"select\",\"id\":\"mode\",\"name\":\"Mode\",\"description\":\"Permission mode\","
                 "\"category\":\"mode\",\"currentValue\":\"%s\","
                 "\"options\":[{\"value\":\"%s\",\"name\":\"%s\",\"description\":\"\"}]}",
                 gMode, gMode, gMode);
        if (!(gConfigOptions[0] == '[') || strcmp(gConfigOptions, "[]") == 0) {
            snprintf(replyConfig, sizeof(replyConfig), "[%s]", modeEntry);
        } else {
            char body[8192];
            size_t len = strlen(gConfigOptions);
            snprintf(body, sizeof(body), "%s", gConfigOptions);
            if (len > 0 && body[len - 1] == ']') body[len - 1] = 0;
            snprintf(replyConfig, sizeof(replyConfig), "%s,%s]", body, modeEntry);
        }

        const char *replyId = id[0] ? id : "3";
        size_t replyCap = strlen(replyId) + strlen(replyConfig) + 64;
        char *reply = (char *)malloc(replyCap);
        if (!reply) {
            send_error(replyId, "shim could not allocate a configuration response");
            return 1;
        }
        snprintf(reply, replyCap,
                 "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"configOptions\":%s}}",
                 replyId, replyConfig);
        out_line(reply);
        plat_lock_enter(&gLogLock); if (gLogIn) fprintf(gLogIn, "[shim] %s\n", forward);; plat_lock_leave(&gLogLock);
        plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", reply); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
        free(reply);
        /* Answered by the shim, not the CLI: drop the watchdog entry. */
        if (id[0]) pending_done(id);
        return 1;
    }

    if (strstr(line, "\"method\":\"session/new\"") || strstr(line, "\"method\":\"session/load\"")) {
        char cwd[512] = "";
        json_string(line, "cwd", cwd, sizeof(cwd));
        if (cwd[0]) snprintf(gCwd, sizeof(gCwd), "%s", cwd);
    }
    if (strstr(line, "\"method\":\"session/prompt\"") && strstr(line, "\"sessionId\":\"")) {
        char sid[128] = "";
        json_string(line, "sessionId", sid, sizeof(sid));
        if (sid[0]) snprintf(gSessionId, sizeof(gSessionId), "%s", sid);
        /* Stash for transparent recovery if the live session was dropped. */
        char pid[64] = "";
        request_id(line, pid, sizeof(pid));
        if (pid[0]) {
            snprintf(gLastPromptId, sizeof(gLastPromptId), "%s", pid);
            char *copy = (char *)malloc(strlen(line) + 1);
            if (copy) { strcpy(copy, line); free(gLastPromptLine); gLastPromptLine = copy; }
        }
        apply_effort();
    }
    return 0;
}

/* ---------- child process ---------- */

/* Caller-identity isolation (mirrors Orca's agent-session-caller-env.js).
   Orca injects one chat's identity into every shim it launches. The first
   doubao.exe acp child starts the shared `doubao.exe --type=service`, which
   outlives every session; if the child inherits these variables the shared
   service pins the FIRST launcher's identity forever, and later sessions'
   command executions run as that chat/bot (wrong ORCA_AGENT_SESSION_ID,
   terminal handle and tool tokens). Doubao's CLI has no per-command identity
   re-injection, so the plugin-side fix is to strip the single-session names
   before spawning: the shared service then carries no chat's identity at all.
   Host-routing variables (ORCA_USER_DATA_PATH, ORCA_CLI_COMMAND, ...) are
   host-level, not per-chat, and stay. */
#if defined(_WIN32)
static const wchar_t *kStripEnv[] = {
    L"ORCA_AGENT_SESSION_ID",
    L"ORCA_TERMINAL_HANDLE",
    L"ORCA_BOT_TOOLS_TOKEN",
    L"ORCA_MCP_TOKEN",
    L"ORCA_AGENT_SESSION_SPAWN_TOKEN",
    L"ORCA_AGENT_SESSION_TOOL_TOKEN",
};

/* Copy of this process's environment with the names above removed.
   Returns a double-null-terminated wide block; free() after CreateProcess.
   NULL on failure (caller falls back to plain inheritance). */
static wchar_t *build_child_env(void) {
    wchar_t *env = GetEnvironmentStringsW();
    if (!env) return NULL;
    size_t cap = 0;
    for (wchar_t *p = env; *p; p += wcslen(p) + 1) cap += wcslen(p) + 1;
    int hasActiveRoot = gActiveAccountRoot[0] != 0;
    size_t rootLen = hasActiveRoot ? wcslen(gActiveAccountRoot) : 0;
    wchar_t *out = (wchar_t *)malloc((cap + rootLen + 32) * sizeof(wchar_t));
    if (!out) { FreeEnvironmentStringsW(env); return NULL; }
    size_t used = 0;
    int stripped = 0;
    int replacedLocalAppData = 0;
    for (wchar_t *p = env; *p; p += wcslen(p) + 1) {
        int drop = 0;
        int callerIdentity = 0;
        for (size_t k = 0; k < sizeof(kStripEnv) / sizeof(kStripEnv[0]); k++) {
            size_t n = wcslen(kStripEnv[k]);
            if (_wcsnicmp(p, kStripEnv[k], n) == 0 && p[n] == L'=') {
                drop = 1;
                callerIdentity = 1;
                break;
            }
        }
        if (!drop && hasActiveRoot && _wcsnicmp(p, L"LOCALAPPDATA", 12) == 0 && p[12] == L'=') {
            drop = 1;
            replacedLocalAppData = 1;
        }
        if (drop) {
            if (callerIdentity) stripped++;
            continue;
        }
        size_t len = wcslen(p) + 1;
        memcpy(out + used, p, len * sizeof(wchar_t));
        used += len;
    }
    if (hasActiveRoot) {
        const wchar_t prefix[] = L"LOCALAPPDATA=";
        size_t plen = wcslen(prefix);
        memcpy(out + used, prefix, plen * sizeof(wchar_t));
        used += plen;
        memcpy(out + used, gActiveAccountRoot, rootLen * sizeof(wchar_t));
        used += rootLen;
        out[used++] = L'\0';
    }
    out[used] = 0;
    FreeEnvironmentStringsW(env);
    if (stripped || replacedLocalAppData) {
        char msg[160];
        if (stripped && replacedLocalAppData)
            snprintf(msg, sizeof(msg), "WATCHDOG stripped %d caller-identity env vars (LOCALAPPDATA redirected to active account)", stripped);
        else if (stripped)
            snprintf(msg, sizeof(msg), "WATCHDOG stripped %d caller-identity env vars", stripped);
        else
            snprintf(msg, sizeof(msg), "WATCHDOG LOCALAPPDATA redirected to active account profile");
        note(msg);
    }
    return out;
}
#else
static const char *kStripEnv[] = {
    "ORCA_AGENT_SESSION_ID",
    "ORCA_TERMINAL_HANDLE",
    "ORCA_BOT_TOOLS_TOKEN",
    "ORCA_MCP_TOKEN",
    "ORCA_AGENT_SESSION_SPAWN_TOKEN",
    "ORCA_AGENT_SESSION_TOOL_TOKEN",
};

/* NULL-terminated copy of environ with the names above removed. The strings
   themselves still point into environ, so only the array is freed. */
static char **build_child_env(void) {
    size_t count = 0;
    for (char **e = environ; *e; e++) count++;
    char **out = (char **)malloc((count + 1) * sizeof(char *));
    if (!out) return NULL;
    size_t used = 0;
    int stripped = 0;
    for (char **e = environ; *e; e++) {
        int drop = 0;
        for (size_t k = 0; k < sizeof(kStripEnv) / sizeof(kStripEnv[0]); k++) {
            size_t n = strlen(kStripEnv[k]);
            if (strncmp(*e, kStripEnv[k], n) == 0 && (*e)[n] == '=') { drop = 1; break; }
        }
        if (drop) { stripped++; continue; }
        out[used++] = *e;
    }
    out[used] = NULL;
    if (stripped) {
        char msg[96];
        snprintf(msg, sizeof(msg), "WATCHDOG stripped %d caller-identity env vars", stripped);
        note(msg);
    }
    return out;
}
#endif

/* ---------- shared service identity hygiene ---------- */
/* Directory policy: the shim must not modify the vendor CLI bundle nor
   terminate unrelated doubao.exe processes. The former auto-patch of
   entry-cli-router/main.js and the polluted-service replacement were removed.
   session/delete is forwarded and falls back to {} on -32601. The plugin does
   not patch the vendor CLI to add unsupported behavior.
   Per-session identity isolation still applies to OUR OWN child via
   build_child_env() above; we never touch other processes. */

#if defined(_WIN32)
static int spawn_child(int handshake) {
    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) { note("WATCHDOG pipe in failed"); return 0; }
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) {
        CloseHandle(in_r); CloseHandle(in_w);
        note("WATCHDOG pipe out failed");
        return 0;
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE errlog = INVALID_HANDLE_VALUE;
    if (gLogDir[0] != 0) {
        path_char errPath[PATH_CAP];
        join_path(errPath, PATH_CAP, gLogDir, PATH_LIT("doubao-acp.err.log"));
        long long size = 0;
        gSpawnErrOffset = path_file_size(errPath, &size) ? size : 0;
        errlog = CreateFileW(errPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    } else {
        gSpawnErrOffset = 0;
    }

    wchar_t localAppData[MAX_PATH];
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) == 0) {
        note("WATCHDOG LOCALAPPDATA is not set");
        CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w);
        if (errlog != INVALID_HANDLE_VALUE) CloseHandle(errlog);
        return 0;
    }
    /* Test hook: point at a patched CLI copy without touching the install. */
    wchar_t exePath[MAX_PATH];
    if (GetEnvironmentVariableW(L"DOUBAO_ACP_CLI_EXE", exePath, MAX_PATH) == 0)
        _snwprintf(exePath, MAX_PATH, L"%s\\doubao_cli\\app\\current\\doubao.exe", localAppData);
    wchar_t cmd[MAX_PATH * 2];
    if (gModel[0] && strcmp(gModel, "-") != 0) {
        wchar_t model[80];
        MultiByteToWideChar(CP_UTF8, 0, gModel, -1, model, 80);
        _snwprintf(cmd, MAX_PATH * 2, L"\"%s\" acp serve --model \"%s\"", exePath, model);
    } else {
        _snwprintf(cmd, MAX_PATH * 2, L"\"%s\" acp serve", exePath);
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = (errlog != INVALID_HANDLE_VALUE) ? errlog : GetStdHandle(STD_ERROR_HANDLE);
    ZeroMemory(&pi, sizeof(pi));

    wchar_t *childEnv = build_child_env();
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_UNICODE_ENVIRONMENT,
                        childEnv, NULL, &si, &pi)) {
        note("WATCHDOG CreateProcess failed");
        if (childEnv) free(childEnv);
        CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w);
        if (errlog != INVALID_HANDLE_VALUE) CloseHandle(errlog);
        return 0;
    }
    if (childEnv) free(childEnv);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (errlog != INVALID_HANDLE_VALUE) CloseHandle(errlog);
    CloseHandle(pi.hThread);

    plat_lock_enter(&gStateLock);
    /* Old handles stay open on purpose: a restarted child keeps its predecessor's
       handles valid, so a racing write fails cleanly instead of hitting a reused handle. */
    gChildIn = in_w;
    gChildOut = out_r;
    gChildProc = pi.hProcess;
    gChildReady = 0;
    InterlockedExchange(&gChildHandshaked, handshake ? 0 : 1);
    InterlockedIncrement(&gChildGen);
    plat_lock_leave(&gStateLock);

    if (handshake) {
        /* A restarted child has no session and no handshake. Initialize it here,
           before anything else can be written, so Orca's next session/new works.
           The reply is swallowed (id 9980001). */
        gSessionId[0] = 0;
        InterlockedExchange(&gChildInitializing, 1);
        static const char *init =
            "{\"jsonrpc\":\"2.0\",\"id\":9980001,\"method\":\"initialize\",\"params\":"
            "{\"protocolVersion\":1,\"clientCapabilities\":{\"fs\":{\"readTextFile\":false,"
            "\"writeTextFile\":false},\"terminal\":false},\"clientInfo\":{\"name\":\"doubao-acp-shim\","
            "\"version\":\"1\"}}}\n";
        DWORD w = 0;
        if (!WriteFile(in_w, init, (DWORD)strlen(init), &w, NULL)) note("WATCHDOG initialize write failed");
    }
    InterlockedExchange(&gChildReady, 1);
    /* gChildHandshaked stays 0 for a restarted child until its initialize reply
       lands; the writer waits on that, not on the handle being published. */

    tick_store(&gLastChildTick, plat_now_ms());
    gSpawnTick = tick_load(&gLastChildTick);
    /* Requests that were in flight in the old child will never be answered;
       keep their ids from colliding with this child's replies. */
    plat_lock_enter(&gStateLock);
    memset(gModelReq, 0, sizeof(gModelReq));
    plat_lock_leave(&gStateLock);
    InterlockedExchange(&gBridgeDown, 0);
    char msg[96];
    snprintf(msg, sizeof(msg), "WATCHDOG child started pid=%lu", (unsigned long)pi.dwProcessId);
    note(msg);
    return 1;
}
#else /* POSIX */
static int spawn_child(int handshake) {
    int in_pair[2] = {-1, -1}, out_pair[2] = {-1, -1};
    if (pipe(in_pair) != 0) { note("WATCHDOG pipe in failed"); return 0; }
    if (pipe(out_pair) != 0) {
        close(in_pair[0]); close(in_pair[1]);
        note("WATCHDOG pipe out failed");
        return 0;
    }
    /* Parent ends must not leak into the CLI. */
    fcntl(in_pair[1], F_SETFD, FD_CLOEXEC);
    fcntl(out_pair[0], F_SETFD, FD_CLOEXEC);

    int errfd = -1;
    if (gLogDir[0] != 0) {
        path_char errPath[PATH_CAP];
        join_path(errPath, PATH_CAP, gLogDir, PATH_LIT("doubao-acp.err.log"));
        long long size = 0;
        gSpawnErrOffset = path_file_size(errPath, &size) ? size : 0;
        errfd = open(errPath, O_WRONLY | O_CREAT | O_APPEND, 0644);
    } else {
        gSpawnErrOffset = 0;
    }

    /* Test hook: point at a patched CLI copy without touching the install. */
    const char *envCli = getenv("DOUBAO_ACP_CLI_EXE");
    char exePath[PATH_MAX];
    if (envCli && envCli[0]) {
        snprintf(exePath, sizeof(exePath), "%s", envCli);
    } else {
        const char *home = getenv("HOME");
        snprintf(exePath, sizeof(exePath),
                 "%s/Library/Application Support/doubao_cli/app/current/doubao", home ? home : "");
    }
    if (access(exePath, X_OK) != 0) {
        char msg[PATH_MAX + 64];
        snprintf(msg, sizeof(msg), "WATCHDOG doubao CLI is not executable: %s", exePath);
        note(msg);
        close(in_pair[0]); close(in_pair[1]); close(out_pair[0]); close(out_pair[1]);
        if (errfd >= 0) close(errfd);
        return 0;
    }

    /* argv is passed as an array: spaces in the install path need no quoting. */
    char *argv[8];
    int argc = 0;
    argv[argc++] = exePath;
    argv[argc++] = (char *)"acp";
    argv[argc++] = (char *)"serve";
    if (gModel[0] && strcmp(gModel, "-") != 0) {
        argv[argc++] = (char *)"--model";
        argv[argc++] = gModel;
    }
    argv[argc] = NULL;

    char **childEnv = build_child_env();

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_pair[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out_pair[1], STDOUT_FILENO);
    if (errfd >= 0) posix_spawn_file_actions_adddup2(&fa, errfd, STDERR_FILENO);
    /* dup2 leaves the original pipe ends open in the child under their old
       numbers; close them so a grandchild holding a write end cannot keep
       pump_child from seeing EOF. The != checks keep 0/1/2 intact if a pipe
       happened to land on one of those numbers. */
    if (in_pair[0] != STDIN_FILENO) posix_spawn_file_actions_addclose(&fa, in_pair[0]);
    if (out_pair[1] != STDOUT_FILENO) posix_spawn_file_actions_addclose(&fa, out_pair[1]);
    if (errfd >= 0 && errfd != STDERR_FILENO) posix_spawn_file_actions_addclose(&fa, errfd);

    pid_t pid = 0;
    int rc = posix_spawn(&pid, exePath, &fa, NULL, argv, childEnv ? childEnv : environ);
    posix_spawn_file_actions_destroy(&fa);
    if (childEnv) free(childEnv);
    if (rc != 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "WATCHDOG posix_spawn failed (%d)", rc);
        note(msg);
        close(in_pair[0]); close(in_pair[1]); close(out_pair[0]); close(out_pair[1]);
        if (errfd >= 0) close(errfd);
        return 0;
    }
    close(in_pair[0]);
    close(out_pair[1]);
    if (errfd >= 0) close(errfd);

    plat_lock_enter(&gStateLock);
    /* Publish the new write end BEFORE closing the old one: closing first lets
       pipe() reuse that number for the new pair, and a racing writer would then
       feed the fresh child a request meant for the dead one. The old read end is
       closed by downstream() once its pump_child() returns. */
    plat_fd oldIn = gChildIn;
    gChildIn = in_pair[1];
    gChildOut = out_pair[0];
    gChildProc = pid;
    gChildExited = 0;
    gChildExitCode = 0;
    gChildReady = 0;
    InterlockedExchange(&gChildHandshaked, handshake ? 0 : 1);
    InterlockedIncrement(&gChildGen);
    plat_lock_leave(&gStateLock);
    if (fd_valid(oldIn)) close(oldIn);

    if (handshake) {
        gSessionId[0] = 0;
        InterlockedExchange(&gChildInitializing, 1);
        static const char *init =
            "{\"jsonrpc\":\"2.0\",\"id\":9980001,\"method\":\"initialize\",\"params\":"
            "{\"protocolVersion\":1,\"clientCapabilities\":{\"fs\":{\"readTextFile\":false,"
            "\"writeTextFile\":false},\"terminal\":false},\"clientInfo\":{\"name\":\"doubao-acp-shim\","
            "\"version\":\"1\"}}}\n";
        if (!write_all(in_pair[1], init, strlen(init))) note("WATCHDOG initialize write failed");
    }
    InterlockedExchange(&gChildReady, 1);

    tick_store(&gLastChildTick, plat_now_ms());
    gSpawnTick = tick_load(&gLastChildTick);
    plat_lock_enter(&gStateLock);
    memset(gModelReq, 0, sizeof(gModelReq));
    plat_lock_leave(&gStateLock);
    InterlockedExchange(&gBridgeDown, 0);
    char msg[96];
    snprintf(msg, sizeof(msg), "WATCHDOG child started pid=%ld", (long)pid);
    note(msg);
    return 1;
}
#endif

static int restart_child(void) {
    LONG n = InterlockedIncrement(&gFastDeaths);
    DWORD backoff = 1000;
    for (int i = 1; i < n && backoff < 16000; i++) backoff *= 2;
    if (backoff > 16000) backoff = 16000;
    char m[96];
    snprintf(m, sizeof(m), "WATCHDOG restart backoff %lums (fast exits=%ld)", (unsigned long)backoff, (long)n);
    note(m);
    for (int attempt = 1; attempt <= RESTART_LIMIT; attempt++) {
        plat_sleep_ms((int)backoff);
        if (InterlockedCompareExchange(&gExit, 1, 1) == 1) return 0;
        if (spawn_child(1)) {
            gRestarts++;
            note("WATCHDOG child restarted");
            return 1;
        }
        note("WATCHDOG child restart attempt failed");
    }
    note("WATCHDOG child restart gave up");
    return 0;
}

/* ---------- threads ---------- */

static THREAD_RET writer_thread(THREAD_ARG arg) {
    (void)arg;
    QNode *held = NULL;
    ULONGLONG heldSince = 0;
    for (;;) {
        if (InterlockedCompareExchange(&gExit, 1, 1) == 1) break;
        if (!held) {
            plat_event_wait(&gQEvent, 300);
            plat_lock_enter(&gStateLock);
            if (gQHead) {
                held = gQHead;
                gQHead = held->next;
                if (!gQHead) gQTail = NULL;
                gQCount--;
            }
            plat_lock_leave(&gStateLock);
            if (!held) continue;
            heldSince = plat_now_ms();
        }

        plat_fd h;
        plat_lock_enter(&gStateLock); h = gChildIn; plat_lock_leave(&gStateLock);
        int alive = child_alive();
        if (!fd_valid(h) || !alive || InterlockedCompareExchange(&gChildReady, 1, 1) != 1 ||
            InterlockedCompareExchange(&gChildHandshaked, 1, 1) != 1) {
            /* The child is down or still handshaking after a restart. Hold this
               request (do not rotate the queue: that would reorder requests)
               and retry once the fresh child is ready for traffic. */
            if (heldSince && plat_now_ms() - heldSince > 15000) {
                char rid[64], msg[160];
                if (request_id(held->line, rid, sizeof(rid))) {
                    snprintf(msg, sizeof(msg),
                             "豆包 CLI 重启后 15 秒内没有完成握手，本回合已中止；请重新打开该对话。");
                    note("WATCHDOG give up waiting for restarted child handshake");
                    send_error(rid, msg);
                }
                free(held->line);
                free(held);
                held = NULL;
                heldSince = 0;
                continue;
            }
            plat_sleep_ms(100);
            continue;
        }

        int ok = write_all(h, held->line, strlen(held->line));
        if (!ok) {
            int err = plat_last_error();
            if (!child_alive()) {
                /* Died mid-write: hold it and retry on the restarted child. */
                plat_sleep_ms(200);
                continue;
            }
            char msg[128];
            snprintf(msg, sizeof(msg), "WATCHDOG write to CLI failed (err=%lu), dropped", (unsigned long)err);
            note(msg);
        }
        free(held->line);
        free(held);
        held = NULL;
    }
    if (held) { free(held->line); free(held); }
    return 0;
}

static THREAD_RET upstream(THREAD_ARG arg) {
    (void)arg;
    char *buf = (char *)malloc(65536);
    char *line = (char *)malloc(LINE_CAP);
    if (!buf || !line) return 0;
    size_t len = 0;
    int overflow = 0;
    int n = 0;
    while ((n = read_fd(plat_stdin_fd(), buf, 65536)) > 0) {
        for (int i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n') {
                line[len] = 0;
                if (overflow) {
                    char msg[96];
                    snprintf(msg, sizeof(msg), "WATCHDOG dropped oversized line (%lu bytes)", (unsigned long)len);
                    note(msg);
                    overflow = 0;
                    len = 0;
                    continue;
                }
                plat_lock_enter(&gLogLock); if (gLogIn) { fprintf(gLogIn, "%s\n", line); fflush(gLogIn); }; plat_lock_leave(&gLogLock);
                char id[64];
                if (request_id(line, id, sizeof(id))) {
                    char method[80] = "";
                    json_string(line, "method", method, sizeof(method));
                    pending_add(id, method);
                }
                if (!handle_orca_line(line)) queue_push(line);
                len = 0;
            } else if (len < LINE_CAP - 1) {
                line[len++] = c;
            } else {
                overflow = 1;
            }
        }
    }
    if (len > 0 && !overflow) {
        line[len] = 0;
        plat_lock_enter(&gLogLock); if (gLogIn) { fprintf(gLogIn, "%s\n", line); fflush(gLogIn); }; plat_lock_leave(&gLogLock);
        char id[64];
        if (request_id(line, id, sizeof(id))) {
            char method[80] = "";
            json_string(line, "method", method, sizeof(method));
            pending_add(id, method);
        }
        if (!handle_orca_line(line)) queue_push(line);
    }
    note("WATCHDOG orca stdin closed");
    fail_all_pending("Orca 已断开豆包桥接连接，本回合已中止；请重新发送。");
    InterlockedExchange(&gExit, 1);
    free(buf);
    free(line);
    return 0;
}

/* Orca's Kimi adapter maps full-access to the ACP mode "auto". Doubao's
   session/new offers default/plan/bypass_permissions only, so add auto to
   availableModes; otherwise Orca refuses to confirm the permission mode. */
static void ensure_auto_available(char *line) {
    const char *key = "\"availableModes\":[";
    char *p = strstr(line, key);
    if (!p || strstr(p, "\"id\":\"auto\"")) return;
    char *end = strchr(p, ']');
    if (!end) return;
    char *q = end - 1;
    while (q > p && (*q == ' ' || *q == '\t')) q--;
    int need_comma = *q != '[';
    const char *entry = "{\"id\":\"auto\",\"name\":\"Auto\"}";
    size_t add = strlen(entry) + (need_comma ? 1 : 0);
    memmove(end + add, end, strlen(end) + 1);
    char *w = end;
    if (need_comma) *w++ = ',';
    memcpy(w, entry, strlen(entry));
}

/* Return the matching closing bracket for a JSON array/object starting at p. */
static char *json_match(char *p) {
    int depth = 0, in_str = 0, esc = 0;
    for (char *q = p; *q; q++) {
        if (in_str) {
            if (esc) esc = 0;
            else if (*q == '\\') esc = 1;
            else if (*q == '"') in_str = 0;
            continue;
        }
        if (*q == '"') { in_str = 1; continue; }
        if (*q == '[' || *q == '{') depth++;
        else if (*q == ']' || *q == '}') {
            depth--;
            if (depth == 0) return q;
        }
    }
    return NULL;
}

/* Insert a "mode" config option when Doubao does not advertise one. Orca's
   Kimi adapter reads this option to decide whether the child's permission
   mode matches the launch mode; without it the child is evicted as
   outgrown before the first prompt. */
static void ensure_mode_entry(char *line) {
    const char *key = "\"configOptions\":[";
    char *p = strstr(line, key);
    if (!p) return;
    if (strstr(p, "\"id\":\"mode\"")) return;
    char *end = json_match(p + strlen(key) - 1);
    if (!end) return;
    char entry[420];
    snprintf(entry, sizeof(entry),
             "{\"type\":\"select\",\"id\":\"mode\",\"name\":\"Mode\","
             "\"description\":\"Permission mode\",\"category\":\"mode\","
             "\"currentValue\":\"%s\",\"options\":["
             "{\"value\":\"default\",\"name\":\"Default\",\"description\":\"\"},"
             "{\"value\":\"plan\",\"name\":\"Plan\",\"description\":\"\"},"
             "{\"value\":\"auto\",\"name\":\"Auto\",\"description\":\"\"},"
             "{\"value\":\"bypass_permissions\",\"name\":\"Bypass permissions\",\"description\":\"\"}"
             "]}", gMode);
    char *q = end - 1;
    while (q > p && (*q == ' ' || *q == '\t')) q--;
    int need_comma = *q != '[';
    size_t add = strlen(entry) + (need_comma ? 1 : 0);
    memmove(end + add, end, strlen(end) + 1);
    char *w = end;
    if (need_comma) *w++ = ',';
    memcpy(w, entry, strlen(entry));
}

/* Orca compares the child's advertised permission mode against the mode it
   launched with; doubao only knows default/plan/bypass_permissions, so we
   advertise Orca's requested mode to avoid a needless child restart. */
static void rewrite_mode(char *line) {
    const char *key = "\"currentModeId\":\"";
    size_t klen = strlen(key);
    char *p = line;
    while ((p = strstr(p, key)) != NULL) {
        char *val = p + klen;
        char *end = strchr(val, '"');
        if (!end) break;
        size_t oldlen = (size_t)(end - val);
        size_t newlen = strlen(gMode);
        if (newlen != oldlen) {
            memmove(val + newlen, val + oldlen, strlen(end) + 1);
        }
        memcpy(val, gMode, newlen);
        p = val + newlen;
    }
    ensure_mode_entry(line);
}

/* optionId of the permission option with the given kind (or the first option
   when kind is NULL). Returns NULL when there is no such option. */
static const char *permission_option(const char *line, const char *kind, char *out, size_t cap) {
    const char *from = line;
    if (kind) {
        char needle[64];
        snprintf(needle, sizeof(needle), "\"kind\":\"%s\"", kind);
        const char *k = strstr(line, needle);
        if (!k) return NULL;
        /* walk back to the optionId that belongs to this option object */
        const char *oid = NULL;
        for (const char *p = k; p >= line; p--) {
            if (p[0] == '{' && p[1] == '"') { oid = strstr(p, "\"optionId\":\""); break; }
        }
        if (!oid || oid > k) return NULL;
        from = oid;
    }
    const char *oid = strstr(from, "\"optionId\":\"");
    if (!oid) return NULL;
    const char *s = oid + 12;
    size_t i = 0;
    while (s[i] && s[i] != '"' && i < cap - 1) { out[i] = s[i]; i++; }
    out[i] = 0;
    return i ? out : NULL;
}

/* Replace the top-level "id":<token> value in a JSON-RPC line (in place). */
static void recover_set_id(char *line, const char *newId) {
    char *p = strstr(line, "\"id\":");
    if (!p) return;
    char *v = p + 5;
    while (*v == ' ' || *v == '\t') v++;
    char *e = v;
    if (*e == '"') { e++; while (*e && *e != '"') { if (*e == '\\' && e[1]) e++; e++; } if (*e) e++; }
    else { while (*e && *e != ',' && *e != '}' && *e != ' ' && *e != '\t') e++; }
    size_t tail = strlen(e);
    memmove(v + strlen(newId), e, tail + 1);
    memcpy(v, newId, strlen(newId));
}

static void recover_reset(void) {
    free(gRecPrompt); gRecPrompt = NULL;
    gRecStage = 0; gRecOrcaId[0] = 0; gRecSid[0] = 0;
}

static void handle_child_line(char *line) {
    tick_store(&gLastChildTick, plat_now_ms());
    char id[64];
    if (request_id(line, id, sizeof(id))) pending_done(id);
    /* Consume the tracked request kind once per reply (1/2 = model, 3 = delete). */
    int reqKind = id[0] ? model_req_take(id) : 0;

    /* ---- transparent prompt recovery (see globals) ---- */
    if (gRecStage == 1 && strcmp(id, REC_LOAD_ID) == 0) {
        if (strstr(line, "\"error\"")) {
            char err[256];
            snprintf(err, sizeof(err),
                     "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32002,\"message\":\"Resource not found\",\"data\":{\"sessionId\":\"%s\"}}}",
                     gRecOrcaId, gRecSid);
            out_line(err);
            plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", err); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
            note("RECOVER reload failed; forwarded sessionNotFound");
            recover_reset();
            return;
        }
        gRecStage = 2;
        recover_set_id(gRecPrompt, REC_RETRY_ID);
        queue_push(gRecPrompt);
        note("RECOVER session reloaded; retrying prompt");
        return;
    }
    if (gRecStage == 2 && strcmp(id, REC_RETRY_ID) == 0) {
        recover_set_id(line, gRecOrcaId);
        snprintf(id, sizeof(id), "%s", gRecOrcaId);
        note("RECOVER retry reply -> Orca");
        recover_reset();
        /* fall through: forward the (re-id'd) reply normally */
    }
    if (gRecStage == 0 && strstr(line, "\"error\"") && strstr(line, "-32002") &&
        id[0] && gLastPromptLine && strcmp(id, gLastPromptId) == 0) {
        char sid[128] = "";
        json_string(line, "sessionId", sid, sizeof(sid));
        if (!sid[0]) snprintf(sid, sizeof(sid), "%s", gSessionId);
        if (sid[0] && gCwd[0]) {
            gRecStage = 1;
            snprintf(gRecOrcaId, sizeof(gRecOrcaId), "%s", id);
            snprintf(gRecSid, sizeof(gRecSid), "%s", sid);
            gRecPrompt = gLastPromptLine; gLastPromptLine = NULL; gLastPromptId[0] = 0;
            /* gCwd came from json_string, i.e. it is still JSON-escaped (\\ for
               each backslash); insert it raw so the CLI parses the real path. */
            char load[2048];
            snprintf(load, sizeof(load),
                     "{\"jsonrpc\":\"2.0\",\"id\":%s,\"method\":\"session/load\",\"params\":{\"sessionId\":\"%s\",\"cwd\":\"%s\",\"mcpServers\":[]}}",
                     REC_LOAD_ID, sid, gCwd);
            queue_push(load);
            note("RECOVER prompt sessionNotFound; reloading session");
            return;
        }
    }

    /* Unpatched CLI has no session/delete: answer {} so Orca's probe works. */
    if (reqKind == 3 && strstr(line, "\"error\"") && strstr(line, "-32601")) {
        char reply[128];
        snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}", id);
        out_line(reply);
        plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", reply); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
        note("CLI has no session/delete; shim answered {}");
        return;
    }
    /* The CLI advertised the id but still refuses it for this account: keep the
       current model instead of failing the whole turn. */
    if (strstr(line, "\"error\"") && strstr(line, "Unknown model") && id[0] &&
        (reqKind == 1 || reqKind == 2)) {
        int kind = reqKind;
        if (kind) {
            char reply[9000];
            if (kind == 1)
                snprintf(reply, sizeof(reply),
                         "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"configOptions\":%s}}",
                         id, gConfigOptions);
            else
                snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}", id);
            out_line(reply);
            plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", reply); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
            note("CLI rejected the model (Unknown model), kept the current one");
            return;
        }
    }
    /* Track tools in flight so a long command is not mistaken for a hang. */
    if (strstr(line, "\"sessionUpdate\":\"tool_call\"")) {
        InterlockedIncrement(&gToolBusy);
    } else if (strstr(line, "\"sessionUpdate\":\"tool_call_update\"") &&
               (strstr(line, "\"status\":\"completed\"") || strstr(line, "\"status\":\"failed\"") ||
                strstr(line, "\"status\":\"cancelled\""))) {
        if (InterlockedDecrement(&gToolBusy) < 0) InterlockedExchange(&gToolBusy, 0);
    }
    if (strstr(line, "\"stopReason\"")) InterlockedExchange(&gToolBusy, 0);
    if (strstr(line, "\"protocolVersion\":") && strstr(line, "\"agentCapabilities\"")) {
        /* Advertise session/delete: see handle_orca_line. */
        char *sc = strstr(line, "\"sessionCapabilities\":{");
        if (sc && !strstr(sc, "\"delete\"")) {
            /* ACP capability flags are empty objects in Orca's schema
               (z.object({_meta?})), so a boolean here makes Orca reject the
               whole initialize reply as "Invalid ACP response: initialize". */
            size_t at = (size_t)(sc - line) + strlen("\"sessionCapabilities\":{");
            const char *after = line + at;
            while (*after == ' ' || *after == '\t') after++;
            /* An empty object needs no trailing comma, or the result is
               {"delete":{},} and Orca rejects it as invalid JSON. */
            const char *ins = (*after == '}') ? "\"delete\":{}" : "\"delete\":{},";
            size_t len = strlen(line), n = strlen(ins);
            if (len + n < LINE_CAP - 1) {
                memmove(line + at + n, line + at, len - at + 1);
                memcpy(line + at, ins, n);
            }
        }
    }

    if (strstr(line, "\"id\":998")) {
        if (InterlockedExchange(&gChildInitializing, 0) == 1) {
            char msg[160];
            snprintf(msg, sizeof(msg), "WATCHDOG restarted child initialized: %.120s", line);
            note(msg);
        }
        /* Only now is the connection really initialized: the CLI answers
           initialize from its own task, so a write ordered right after ours
           can still be read first. Let requests through on the reply, not on
           our write. */
        InterlockedExchange(&gChildHandshaked, 1);
        InterlockedExchange(&gChildReady, 1);
        return;
    }
    if (strstr(line, "\"id\":99")) {
        InterlockedExchange(&gSyntheticConfigReply, 1);
        { char msg[256]; snprintf(msg, sizeof(msg), "doubao reply: %.200s", line); note(msg); }
        /* Mode changes have no configOptions and must not publish a
           stale update: doing so would erase the mode entry the
           synthetic reply just returned. Effort changes do. */
        if (strstr(line, "\"configOptions\":[")) {
            capture_config_options(line);
            if (gSessionId[0] != 0) {
                char update[9000];
                snprintf(update, sizeof(update),
                         "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
                         "\"update\":{\"sessionUpdate\":\"config_option_update\",\"configOptions\":%s}}}",
                         gSessionId, gConfigOptions);
                out_line(update);
                plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", update); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
            }
        }
        return;
    }
    if (strstr(line, "\"method\":\"session/request_permission\"")) {
        /* Orca runs these chats in full-access, so a permission question from the
           CLI has no user behind it who wants to be asked. In auto mode answer it
           here (prefer allow_always, else allow_once) and never forward it; in
           plan/default mode it still goes to Orca. */
        if (strcmp(gMode, "auto") == 0) {
            char rid[64] = "";
            request_id(line, rid, sizeof(rid));
            static char optBuf[64];
            const char *opt = permission_option(line, "allow_always", optBuf, sizeof(optBuf));
            if (!opt) opt = permission_option(line, "allow_once", optBuf, sizeof(optBuf));
            if (!opt) opt = permission_option(line, NULL, optBuf, sizeof(optBuf));
            if (rid[0] && opt) {
                char reply[192];
                snprintf(reply, sizeof(reply),
                         "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"outcome\":{\"outcome\":\"selected\",\"optionId\":\"%s\"}}}",
                         rid, opt);
                enqueue_line(reply);
                plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim auto-allowed] %s\n", reply); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
                note("WATCHDOG auto-allowed permission request");
                return;
            }
        }
    }
    if (strstr(line, "\"configOptions\":[")) {
        capture_config_options(line);
    }
    capture_models(line);
    if (gSessionId[0] == 0) json_string(line, "sessionId", gSessionId, sizeof(gSessionId));
    ensure_auto_available(line);
    rewrite_mode(line);
    plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "%s\n", line); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
    out_line(line);
}

static void pump_child(plat_fd h) {
    char *buf = (char *)malloc(65536);
    char *line = (char *)malloc(LINE_CAP);
    if (!buf || !line) return;
    size_t len = 0;
    int overflow = 0;
    int n = 0;
    while ((n = read_fd(h, buf, 65536)) > 0) {
        tick_store(&gLastChildTick, plat_now_ms());
        for (int i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n') {
                line[len] = 0;
                if (overflow) {
                    note("WATCHDOG dropped oversized CLI line");
                    overflow = 0;
                    len = 0;
                    continue;
                }
                handle_child_line(line);
                len = 0;
            } else if (len < LINE_CAP - 1) {
                line[len++] = c;
            } else {
                overflow = 1;
            }
        }
    }
    free(buf);
    free(line);
}

static THREAD_RET downstream(THREAD_ARG arg) {
    (void)arg;
#if !defined(_WIN32)
    /* Read end used by the previous pump_child(). A watchdog restart can land
       during the 500 ms sleep below, so the generation check alone would miss
       it and the old read end would never be closed (one fd leaked per
       restart). */
    plat_fd last = PLAT_FD_INVALID;
#endif
    for (;;) {
        if (InterlockedCompareExchange(&gExit, 1, 1) == 1) break;
        plat_fd h;
        LONG gen;
        plat_lock_enter(&gStateLock); h = gChildOut; gen = gChildGen; plat_lock_leave(&gStateLock);
#if !defined(_WIN32)
        /* spawn_child() publishes the new read end before this thread notices;
           the pump on the old one has returned, so it can be closed here
           without a race. Windows keeps its handle semantics (old handles stay
           open on purpose). */
        if (fd_valid(last) && last != h) { close(last); last = PLAT_FD_INVALID; }
#endif
        if (!fd_valid(h)) { plat_sleep_ms(200); continue; }
        pump_child(h);
#if !defined(_WIN32)
        last = h;
#endif
        plat_sleep_ms(300);
        LONG nowGen;
        plat_lock_enter(&gStateLock); nowGen = gChildGen; plat_lock_leave(&gStateLock);
        if (nowGen != gen) {
#if !defined(_WIN32)
            /* spawn_child() published a fresh read end; the pump on the old one
               has returned, so this fd can be closed without a race. */
            close(h);
            last = PLAT_FD_INVALID;
#endif
            continue;
        }
        /* The watchdog is about to restart it; don't spin on a dead pipe. */
        plat_sleep_ms(500);
    }
#if !defined(_WIN32)
    if (fd_valid(last)) close(last);
#endif
    return 0;
}

static THREAD_RET watchdog(THREAD_ARG arg) {
    (void)arg;
    for (;;) {
        plat_sleep_ms(500);
        if (InterlockedCompareExchange(&gExit, 1, 1) == 1) return 0;
        cap_full_logs();
        if (account_generation_changed()) {
            note("WATCHDOG account generation changed; isolating old session");
            fail_all_pending("豆包账号已切换；为避免旧会话跨账号继续，本会话已隔离。请新建聊天后重试。");
            InterlockedExchange(&gExit, 1);
            return 0;
        }

        int code = 0;
        if (child_exit_status(&code)) {
            ULONGLONG now0 = plat_now_ms();
            ULONGLONG life = now0 > gSpawnTick ? now0 - gSpawnTick : 0;
            char m[160];
            snprintf(m, sizeof(m), "WATCHDOG child exited code=%lu after %llums", (unsigned long)code,
                     (unsigned long long)life);
            note(m);
            if (life > 20000) InterlockedExchange(&gFastDeaths, 0);

            /* A model override can become invalid after switching accounts or
               when a provider removes an id. Retry exactly once without it;
               future requests then use the CLI's account-local default. */
            if (life <= 20000 && gModel[0] && strcmp(gModel, "-") != 0 &&
                InterlockedCompareExchange(&gModelFallbackTried, 0, 0) == 0 &&
                current_child_rejected_model()) {
                disable_rejected_model();
                fail_all_pending("配置的豆包模型在当前账号不可用；桥接已去掉 --model 自动重启，请重新发送本条消息。");
                child_invalidate();
                if (spawn_child(1)) {
                    note("WATCHDOG model fallback child restarted");
                    continue;
                }
                note("WATCHDOG model fallback restart failed");
            }

            if (InterlockedCompareExchange(&gFastDeaths, 1, 1) >= FAST_DEATH_LIMIT) {
                /* It dies within seconds every time: restarting in a loop would only
                   spin the CLI and leave Orca waiting. Report it and stop trying. */
                char why[256], msg[640];
                cli_err_tail(why, sizeof(why));
                if (why[0])
                    snprintf(msg, sizeof(msg),
                             "豆包 CLI 启动后立即退出（code=%lu）。原因：%s。请先运行 `doubao login` 检查登录，"
                             "再重新打开该对话；桥接已暂停自动重启，60 秒后自动重试。",
                             (unsigned long)code, why);
                else
                    snprintf(msg, sizeof(msg),
                             "豆包 CLI 启动后立即退出（code=%lu），桥接已暂停自动重启，60 秒后自动重试。",
                             (unsigned long)code);
                snprintf(gBridgeMsgBuf, sizeof(gBridgeMsgBuf), "%s", msg);
                gBridgeMsg = gBridgeMsgBuf;
                note("WATCHDOG bridge down (cli keeps dying on start)");
                fail_all_pending(msg);
                InterlockedExchange(&gBridgeDown, 1);
                gBridgeRetryTick = now0;
                /* Drop the dead handle/pid: otherwise every watchdog tick sees the
                   same exit and the 60 s bridge-down retry below is never reached. */
                child_invalidate();
                continue;
            }

            fail_all_pending("豆包 CLI 进程已退出（桥接正在自动重启），本回合已中止，请重新发送。");
            if (!restart_child()) {
                InterlockedExchange(&gExit, 1);
                return 0;
            }
            continue;
        }

        if (InterlockedCompareExchange(&gBridgeDown, 1, 1) == 1) {
            ULONGLONG now1 = plat_now_ms();
            if (now1 - gBridgeRetryTick > 60000) {
                gBridgeRetryTick = now1;
                note("WATCHDOG bridge-down retry");
                InterlockedExchange(&gFastDeaths, 0);
                if (spawn_child(1)) {
                    note("WATCHDOG bridge recovered");
                }
            }
            continue;
        }

        ULONGLONG now = plat_now_ms();
        ULONGLONG lastTick = tick_load(&gLastChildTick);
        char warnIds[PENDING_CAP][64];
        char abortIds[PENDING_CAP][64];
        int warnN = 0, abortN = 0;
        unsigned long warnSec = gWarnMs / 1000;
        plat_lock_enter(&gStateLock);
        for (int i = 0; i < PENDING_CAP; i++) {
            if (!gPending[i].used) continue;
            ULONGLONG since = gPending[i].start > lastTick ? gPending[i].start : lastTick;
            ULONGLONG idle = now > since ? now - since : 0;
            int isPrompt = strcmp(gPending[i].method, "session/prompt") == 0;
            /* A tool in flight explains the silence: give it twice the time. */
            int toolBusy = isPrompt && InterlockedCompareExchange(&gToolBusy, 0, 0) > 0;
            DWORD warnAt = isPrompt ? gWarnMs : gReqMs;
            if (toolBusy) warnAt *= 2;
            DWORD abortAt = isPrompt ? gAbortMs : (gReqMs * 2);
            if (!gPending[i].warned && idle >= warnAt) {
                copy_bounded(warnIds[warnN], sizeof(warnIds[warnN]), gPending[i].id);
                warnN++;
                gPending[i].warned = 1;
                warnSec = warnAt / 1000;
            }
            if (abortAt && idle >= abortAt) {
                copy_bounded(abortIds[abortN], sizeof(abortIds[abortN]), gPending[i].id);
                abortN++;
                gPending[i].used = 0;
            }
        }
        plat_lock_leave(&gStateLock);

        for (int i = 0; i < warnN; i++) {
            char msg[256];
            if (gAbortMs)
                snprintf(msg, sizeof(msg),
                         "⚠️ 桥接提示：豆包 CLI 已 %lu 秒没有新输出（若正在跑长命令属正常）；到 %lu 秒会自动中止本回合。",
                         (unsigned long)warnSec, (unsigned long)(gAbortMs / 1000));
            else
                snprintf(msg, sizeof(msg),
                         "⚠️ 桥接提示：豆包 CLI 已 %lu 秒没有新输出。若它正在执行长命令这是正常的；若确认已卡死，请直接停止本回合或重新打开对话。",
                         (unsigned long)warnSec);
            send_notice(msg);
            char log[128];
            snprintf(log, sizeof(log), "WATCHDOG no output for %lus on id=%.63s", warnSec, warnIds[i]);
            note(log);
        }
        for (int i = 0; i < abortN; i++) {
            send_error(abortIds[i], "豆包 CLI 无响应（超时），本回合已中止；请重试，或重新打开该对话。");
            char msg[128];
            snprintf(msg, sizeof(msg), "WATCHDOG aborted stalled request id=%.63s", abortIds[i]);
            note(msg);
        }
    }
}

static void load_watchdog_config(void) {
    char dir[MAX_PATH] = "";
#if defined(_WIN32)
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (n > 0) {
        char *slash = strrchr(exe, '\\');
        if (slash) {
            *(slash + 1) = 0;
            copy_bounded(dir, sizeof(dir), exe);
        }
    }
#else
    char exe[PATH_MAX];
    if (self_exe_path(exe, sizeof(exe))) {
        char *slash = strrchr(exe, '/');
        if (slash) { *(slash + 1) = 0; snprintf(dir, sizeof(dir), "%s", exe); }
    }
#endif
    char path[MAX_PATH];
    if (dir[0]) {
        snprintf(path, sizeof(path), "%sdoubao-acp-watchdog.txt", dir);
        FILE *f = fopen(path, "rb");
        if (f) {
            char line[128];
            while (fgets(line, sizeof(line), f)) {
                unsigned long v = 0;
                if (sscanf(line, "warn=%lu", &v) == 1 && v >= 5000) gWarnMs = (DWORD)v;
                else if (sscanf(line, "abort=%lu", &v) == 1 && (v == 0 || v >= 10000)) gAbortMs = (DWORD)v;
                else if (sscanf(line, "request=%lu", &v) == 1 && v >= 5000) gReqMs = (DWORD)v;
            }
            fclose(f);
        }
        snprintf(path, sizeof(path), "%sdoubao-acp-model.txt", dir);
        FILE *m = fopen(path, "rb");
        if (m) {
            char line[128];
            if (fgets(line, sizeof(line), m)) {
                size_t i = strlen(line);
                while (i > 0 && (line[i - 1] == '\n' || line[i - 1] == '\r' || line[i - 1] == ' ')) line[--i] = 0;
                if (i > 0 && i < sizeof(gModel)) snprintf(gModel, sizeof(gModel), "%s", line);
            }
            fclose(m);
        }
        snprintf(gAccountGenerationFile, sizeof(gAccountGenerationFile), "%sdoubao-acp-account-generation.txt", dir);
        FILE *generation = fopen(gAccountGenerationFile, "rb");
        if (generation) {
            if (!fgets(gAccountGeneration, sizeof(gAccountGeneration), generation)) gAccountGeneration[0] = 0;
            fclose(generation);
        }
#if defined(_WIN32)
        snprintf(path, sizeof(path), "%sdoubao-acp-active-account.txt", dir);
        FILE *activeAccount = fopen(path, "rb");
        if (activeAccount) {
            char root[PATH_CAP * 2] = "";
            if (fgets(root, sizeof(root), activeAccount)) {
                size_t i = strlen(root);
                while (i > 0 && (root[i - 1] == '\n' || root[i - 1] == '\r' || root[i - 1] == ' ' || root[i - 1] == '\t')) root[--i] = 0;
                if (i > 0) MultiByteToWideChar(CP_UTF8, 0, root, -1, gActiveAccountRoot, PATH_CAP);
            }
            fclose(activeAccount);
        }
#endif
    }
    char *env;
    if ((env = getenv("DOUBAO_ACP_WARN_MS")) != NULL) { unsigned long v = strtoul(env, NULL, 10); if (v >= 5000) gWarnMs = (DWORD)v; }
    if ((env = getenv("DOUBAO_ACP_ABORT_MS")) != NULL) { unsigned long v = strtoul(env, NULL, 10); if (v == 0 || v >= 10000) gAbortMs = (DWORD)v; }
    if ((env = getenv("DOUBAO_ACP_REQUEST_MS")) != NULL) { unsigned long v = strtoul(env, NULL, 10); if (v >= 5000) gReqMs = (DWORD)v; }
    if ((env = getenv("DOUBAO_ACP_MODEL")) != NULL && env[0] && strlen(env) < sizeof(gModel)) snprintf(gModel, sizeof(gModel), "%s", env);
    if (gAbortMs && gAbortMs < gWarnMs) gAbortMs = gWarnMs * 2;
}

static int account_generation_changed(void) {
    if (!gAccountGenerationFile[0]) return 0;
    char current[sizeof(gAccountGeneration)] = "";
    FILE *f = fopen(gAccountGenerationFile, "rb");
    if (f) {
        if (!fgets(current, sizeof(current), f)) current[0] = 0;
        fclose(f);
    }
    if (strcmp(current, gAccountGeneration) == 0) return 0;
    copy_bounded(gAccountGeneration, sizeof(gAccountGeneration), current);
    return 1;
}

static void stop_child(void) {
#if defined(_WIN32)
    plat_proc proc;
    plat_lock_enter(&gStateLock); proc = gChildProc; plat_lock_leave(&gStateLock);
    if (proc != PLAT_PROC_INVALID) TerminateProcess(proc, 0);
#else
    plat_lock_enter(&gStateLock);
    child_poll_locked();
    pid_t pid = gChildExited ? 0 : gChildProc;
    /* Signal while holding the lock: the watchdog cannot reap (and the OS
       cannot reuse) this pid between the check and the kill. */
    if (pid > 0) kill(pid, SIGTERM);
    plat_lock_leave(&gStateLock);
    if (pid <= 0) return;
    for (int i = 0; i < 10; i++) {
        plat_sleep_ms(50);
        if (!child_alive()) return;
    }
    plat_lock_enter(&gStateLock);
    child_poll_locked();
    int still_ours = !gChildExited && gChildProc == pid;
    if (still_ours) kill(pid, SIGKILL);
    plat_lock_leave(&gStateLock);
    if (!still_ours) return;
    /* The child is a zombie we own until reaped, so its pid cannot be reused. */
    int status = 0;
    waitpid(pid, &status, 0);
    plat_lock_enter(&gStateLock);
    gChildExited = 1;
    gChildExitCode = 0;
    plat_lock_leave(&gStateLock);
#endif
}

int main(int argc, char **argv) {
    plat_lock_init(&gOutLock);
    plat_lock_init(&gLogLock);
    plat_lock_init(&gStateLock);
#if !defined(_WIN32)
    /* Orca may close its end of the pipes at any time; a SIGPIPE must not kill
       the shim before it can fail the pending requests. */
    signal(SIGPIPE, SIG_IGN);
#endif
    init_log_dir();
    init_effort_file();
#if defined(_WIN32)
    note(GetCommandLineA());
#else
    char cmdline[1024];
    size_t cmdlen = 0;
    for (int i = 0; i < argc; i++) {
        int w = snprintf(cmdline + cmdlen, sizeof(cmdline) - cmdlen, "%s%s", i ? " " : "", argv[i]);
        if (w < 0) break;
        cmdlen += (size_t)w;
        if (cmdlen >= sizeof(cmdline)) { cmdlen = sizeof(cmdline) - 1; break; }
    }
    cmdline[cmdlen] = 0;
    note(cmdline);
#endif
    /* Full chat-traffic logging is opt-in and capped; default off (policy). */
    {
        const char *fl = getenv("DOUBAO_ACP_LOG_FULL");
        gFullLog = (fl && strcmp(fl, "1") == 0) ? 1 : 0;
    }
    if (gFullLog && gLogDir[0] != 0) {
        join_path(gInPath, PATH_CAP * 2, gLogDir, PATH_LIT("acp-in.log"));
        join_path(gOutPath, PATH_CAP * 2, gLogDir, PATH_LIT("acp-out.log"));
        rotate_if_big(gInPath, LOG_CAP_BYTES);
        rotate_if_big(gOutPath, LOG_CAP_BYTES);
        gLogIn = path_fopen(gInPath, PATH_LIT("ab"));
        gLogOut = path_fopen(gOutPath, PATH_LIT("ab"));
    }

    if (has_flag(argc, argv, "--version") || has_flag(argc, argv, "-v")) {
        printf("kimi, version 2.5.1\n");
        return 0;
    }
    if (has_flag(argc, argv, "--help") || has_flag(argc, argv, "-h")) {
        printf("usage: kimi [acp]\n");
        return 0;
    }

    load_watchdog_config();
    {
        char msg[128];
        snprintf(msg, sizeof(msg), "WATCHDOG armed warn=%lums abort=%lums request=%lums",
                 (unsigned long)gWarnMs, (unsigned long)gAbortMs, (unsigned long)gReqMs);
        note(msg);
    }

    plat_event_init(&gQEvent);
    if (!spawn_child(0)) {
        note("WATCHDOG first spawn failed");
        return 127;
    }
    /* Catch the common invalid-model failure before consuming Orca's first
       initialize request. A valid CLI remains alive through this short grace
       window; an invalid --model exits immediately with a diagnostic. */
    if (gModel[0] && strcmp(gModel, "-") != 0) {
        for (int waited = 0; waited < 1000; waited += 50) {
            int code = 0;
            if (child_exit_status(&code)) {
                if (current_child_rejected_model()) {
                    disable_rejected_model();
                    child_invalidate();
                    if (!spawn_child(0)) {
                        note("WATCHDOG initial model fallback spawn failed");
                        return 127;
                    }
                }
                break;
            }
            plat_sleep_ms(50);
        }
    }
    note("relay started");

#if defined(_WIN32)
    HANDLE threads[3];
    threads[0] = CreateThread(NULL, 0, upstream, NULL, 0, NULL);
    threads[1] = CreateThread(NULL, 0, downstream, NULL, 0, NULL);
    threads[2] = CreateThread(NULL, 0, writer_thread, NULL, 0, NULL);
    HANDLE wd = CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
#else
    int started = 1;
    started &= start_thread(upstream);
    started &= start_thread(downstream);
    started &= start_thread(writer_thread);
    started &= start_thread(watchdog);
    if (!started) note("WATCHDOG thread start failed");
#endif

    while (InterlockedCompareExchange(&gExit, 1, 1) == 0) plat_sleep_ms(200);

    /* Give a dying child a moment to flush, then leave. */
    plat_sleep_ms(200);
    note("relay stopping");
    /* Orca's stdin closed: it is done with us, so fail whatever is still pending
       with a real message instead of letting the chat sit on "正在发送…". */
    fail_all_pending("Orca 已断开豆包桥接连接，本回合已中止；请重新发送。");
#if defined(_WIN32)
    for (int i = 0; i < 3; i++) if (threads[i]) WaitForSingleObject(threads[i], 1000);
    if (wd) WaitForSingleObject(wd, 1000);
#else
    for (int waited = 0; waited < 1000 && InterlockedCompareExchange(&gThreadsActive, 0, 0) > 0; waited += 50)
        plat_sleep_ms(50);
#endif

    stop_child();
    return 0;
}
