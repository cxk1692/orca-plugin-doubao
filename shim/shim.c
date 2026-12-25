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
#include <wchar.h>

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
static struct { char id[64]; int kind; char model[MODEL_ID_LEN]; } gModelReq[MODEL_REQ_CAP];
/* Orca's launch permission mode. Doubao advertises ACP modes, while Orca compares
   its own full-access/auto/ask value against the child's currentModeId. Advertise
   the Orca value so a Kimi chat is not evicted as "outgrown" on its first message. */
static char gMode[32] = "auto";
static char gModeReply[32] = "auto"; /* ACP mode configOption currentValue echoed to Orca */
static char gPermMode[32] = "auto"; /* allow_all (permissions) configOption currentValue echoed to Orca */
static char gSessionEffort[32] = ""; /* explicit session effort target (argv or native effort set) */
static char gLastSynthEffort[32] = ""; /* target of the in-flight synthetic effort set */
static char gShimWrittenEffort[32] = ""; /* last effort value the shim itself wrote to effort.txt */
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

/* Effort value written by the panel (auto = leave it alone). Re-read before
   every prompt, so a change takes effect on the next turn. */
static char gEffortFile[MAX_PATH] = "";
/* The panel updates this non-secret generation marker before an account
   switch. Existing shims then exit and stop only their own CLI child, so an
   old conversation cannot silently continue under the new account. */
static char gAccountGenerationFile[MAX_PATH] = "";
static char gAccountGeneration[128] = "";
/* The worker refreshes this non-secret snapshot from `doubao model list --json`
   after a verified login. It is account-bound and contains only model ids and
   display names. The shim uses it for both the actual `--model` launch and the
   ACP model catalog Orca displays. */
static path_char gAccountModelsFile[PATH_CAP] = {0};
static path_char gLastModelFile[PATH_CAP] = {0};
static char gAccountModelsJson[64 * 1024] = "";
static char gAccountModelFingerprint[65] = "";
static char gAccountModelIds[MODEL_ID_CAP][MODEL_ID_LEN];
static char gAccountModelNames[MODEL_ID_CAP][256];
static int gAccountModelCount = 0;
static char gAccountModelUserId[64] = "";
static char gExplicitSessionModel[MODEL_ID_LEN] = "";
static char gAccountModelFileHash[17] = "";
static long long gAccountModelLastCheckMs = 0;
static int account_generation_changed(void);
static void reload_account_models_if_changed(int force);
static void resolve_remembered_model(void);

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
static char gCurrentModel[MODEL_ID_LEN] = "";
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

/* Copy a balanced JSON object value without depending on a JSON library. The
   worker produced this file with JSON.stringify; the shim only needs to relay
   the already-validated `acpModels` object and read a few string fields. */
static int json_object(const char *line, const char *key, char *out, size_t cap) {
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(line, needle);
    if (!p) return 0;
    p += strlen(needle);
    while (*p && *p != ':') p++;
    if (*p++ != ':') return 0;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '{') return 0;
    int depth = 0, in_string = 0, escaped = 0;
    size_t n = 0;
    for (; *p && n + 1 < cap; p++) {
        char c = *p;
        out[n++] = c;
        if (in_string) {
            if (escaped) escaped = 0;
            else if (c == '\\') escaped = 1;
            else if (c == '"') in_string = 0;
        } else if (c == '"') in_string = 1;
        else if (c == '{') depth++;
        else if (c == '}' && --depth == 0) { out[n] = 0; return 1; }
    }
    out[0] = 0;
    return 0;
}

static void init_account_model_files(void) {
    path_char exe[PATH_CAP];
#if defined(_WIN32)
    DWORD n = GetModuleFileNameW(NULL, exe, PATH_CAP);
    if (n == 0 || n >= PATH_CAP) return;
    wchar_t *slash = wcsrchr(exe, L'\\');
#else
    if (!self_exe_path(exe, sizeof(exe))) return;
    char *slash = strrchr(exe, '/');
#endif
    if (!slash) return;
    *slash = 0;
    join_path(gAccountModelsFile, PATH_CAP, exe, PATH_LIT("doubao-acp-account-models.json"));
    join_path(gLastModelFile, PATH_CAP, exe, PATH_LIT("doubao-acp-last-model.txt"));
}

static void load_account_model_state(void) {
    gAccountModelsJson[0] = 0;
    gAccountModelFingerprint[0] = 0;
    gAccountModelCount = 0;
    gAccountModelUserId[0] = 0;
    if (!gAccountModelsFile[0]) return;
    FILE *f = path_fopen(gAccountModelsFile, PATH_LIT("rb"));
    if (!f) return;
    char *text = (char *)malloc(128 * 1024);
    if (!text) { fclose(f); return; }
    size_t n = fread(text, 1, 128 * 1024 - 1, f);
    fclose(f);
    text[n] = 0;
    if (!json_object(text, "acpModels", gAccountModelsJson, sizeof(gAccountModelsJson))) {
        free(text);
        return;
    }
    json_string(text, "fingerprint", gAccountModelFingerprint, sizeof(gAccountModelFingerprint));
    char uid[64] = "";
    if (json_string(text, "userId", uid, sizeof(uid)) && uid[0] && strspn(uid, "0123456789") == strlen(uid)) {
        copy_bounded(gAccountModelUserId, sizeof(gAccountModelUserId), uid);
    }
    const char *p = strstr(gAccountModelsJson, "\"availableModels\":[");
    if (p) {
        p += strlen("\"availableModels\":[");
        while (*p && gAccountModelCount < MODEL_ID_CAP) {
            const char *idp = strstr(p, "\"modelId\":\"");
            if (!idp) break;
            idp += strlen("\"modelId\":\"");
            const char *ide = strchr(idp, '"');
            if (!ide || (size_t)(ide - idp) >= MODEL_ID_LEN) break;
            const char *namep = strstr(ide, "\"name\":\"");
            const char *namee = namep ? strchr(namep + strlen("\"name\":\""), '"') : NULL;
            int at = gAccountModelCount++;
            size_t ilen = (size_t)(ide - idp);
            memcpy(gAccountModelIds[at], idp, ilen); gAccountModelIds[at][ilen] = 0;
            if (namep && namee) {
                namep += strlen("\"name\":\"");
                size_t len = (size_t)(namee - namep);
                if (len >= sizeof(gAccountModelNames[at])) len = sizeof(gAccountModelNames[at]) - 1;
                memcpy(gAccountModelNames[at], namep, len); gAccountModelNames[at][len] = 0;
                p = namee + 1;
            } else {
                copy_bounded(gAccountModelNames[at], sizeof(gAccountModelNames[at]), gAccountModelIds[at]);
                p = ide + 1;
            }
        }
    }
    free(text);
}

static int ascii_casecmp(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return (int)ca - (int)cb;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

/* Lowercase ASCII letters/digits, drop ASCII punctuation/spaces, keep non-ASCII
   (UTF-8) bytes verbatim: "k3.2 flash" -> "k32flash", "Kimi K3.2 Flash" -> "kimik32flash". */
static void normalize_model_key(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80) out[o++] = (char)c;
    }
    out[o] = 0;
}

static int account_model_resolve(const char *value, char *out, size_t cap) {
    if (!value || !value[0]) return 0;
    /* 1. Exact model ID or display name. */
    for (int i = 0; i < gAccountModelCount; i++) {
        if (strcmp(value, gAccountModelIds[i]) == 0 || strcmp(value, gAccountModelNames[i]) == 0) {
            copy_bounded(out, cap, gAccountModelIds[i]);
            return 1;
        }
    }
    /* 2. Case-insensitive model ID or display name. */
    for (int i = 0; i < gAccountModelCount; i++) {
        if (ascii_casecmp(value, gAccountModelIds[i]) == 0 || ascii_casecmp(value, gAccountModelNames[i]) == 0) {
            copy_bounded(out, cap, gAccountModelIds[i]);
            return 1;
        }
    }
    /* 3. Unique normalized fragment ("k3.2 flash", "kimi k3.2", etc.). Ambiguous input
       (e.g. just "k3" matching several models) deliberately resolves to nothing. */
    if (strlen(value) < 3 || gAccountModelCount <= 0) return 0;
    char nk[MODEL_ID_LEN];
    normalize_model_key(value, nk, sizeof(nk));
    if (strlen(nk) < 2) return 0;
    int found = -1, count = 0;
    for (int i = 0; i < gAccountModelCount; i++) {
        char nn[sizeof(gAccountModelNames[0])], ni[MODEL_ID_LEN];
        normalize_model_key(gAccountModelNames[i], nn, sizeof(nn));
        normalize_model_key(gAccountModelIds[i], ni, sizeof(ni));
        if ((nn[0] && strstr(nn, nk)) || (ni[0] && strstr(ni, nk))) {
            found = i;
            count++;
        }
    }
    if (count == 1 && found >= 0) {
        copy_bounded(out, cap, gAccountModelIds[found]);
        return 1;
    }
    return 0;
}

static void set_account_current_model(const char *id) {
    if (!id || !id[0] || !gAccountModelsJson[0]) return;
    char *value = strstr(gAccountModelsJson, "\"currentModelId\":\"");
    if (!value) return;
    value += strlen("\"currentModelId\":\"");
    char *end = strchr(value, '"');
    if (!end) return;
    size_t oldLen = (size_t)(end - value), newLen = strlen(id), used = strlen(gAccountModelsJson);
    if (used - oldLen + newLen >= sizeof(gAccountModelsJson)) return;
    memmove(value + newLen, end, used - (size_t)(end - gAccountModelsJson) + 1);
    memcpy(value, id, newLen);
}

static int safe_json_token(const char *value) {
    if (!value || !value[0]) return 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (*p < 0x20 || *p == '"' || *p == '\\') return 0;
    }
    return 1;
}

/* Replace the string value of "key" in a JSON line, in place. */
static int replace_json_string_value(char *line, size_t cap, const char *key, const char *value) {
    if (!line || !key || !safe_json_token(value)) return 0;
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    char *p = strstr(line, needle);
    if (!p) return 0;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return 0;
    char *valueStart = p + 1;
    char *end = valueStart;
    while (*end && *end != '"') {
        if (*end == '\\' && end[1]) end++;
        end++;
    }
    if (*end != '"') return 0;
    size_t oldLen = (size_t)(end - valueStart), newLen = strlen(value), used = strlen(line);
    if (oldLen == newLen) {
        memcpy(valueStart, value, newLen);
        return 1;
    }
    if (used - oldLen + newLen >= cap - 1) return 0;
    memmove(valueStart + newLen, end, used - (size_t)(end - line) + 1);
    memcpy(valueStart, value, newLen);
    return 1;
}

static char *balanced_end(char *open, char openCh, char closeCh) {
    if (!open || *open != openCh) return NULL;
    int depth = 0, inString = 0, escaped = 0;
    for (char *p = open; *p; p++) {
        char c = *p;
        if (inString) {
            if (escaped) escaped = 0;
            else if (c == '\\') escaped = 1;
            else if (c == '"') inString = 0;
        } else if (c == '"') inString = 1;
        else if (c == openCh) depth++;
        else if (c == closeCh && --depth == 0) return p + 1;
    }
    return NULL;
}

/* Refresh the availableModels catalog from the current account snapshot while
   preserving the CLI's own currentModelId (never overwriting it with a cached
   default the CLI did not choose). */
static void apply_account_models(char *line) {
    reload_account_models_if_changed(0);
    if (!gAccountModelsJson[0] || !strstr(line, "\"models\"")) return;
    char *mkey = strstr(line, "\"models\"");
    if (!mkey) return;
    mkey += strlen("\"models\"");
    while (*mkey == ' ' || *mkey == '\t' || *mkey == '\r' || *mkey == '\n') mkey++;
    if (*mkey != ':') return;
    mkey++;
    while (*mkey == ' ' || *mkey == '\t' || *mkey == '\r' || *mkey == '\n') mkey++;
    char *mend = balanced_end(mkey, '{', '}');
    if (!mend) return;
    char *akey = strstr(mkey, "\"availableModels\"");
    if (!akey || akey >= mend) return;
    akey += strlen("\"availableModels\"");
    while (*akey == ' ' || *akey == '\t' || *akey == '\r' || *akey == '\n') akey++;
    if (*akey != ':') return;
    akey++;
    while (*akey == ' ' || *akey == '\t' || *akey == '\r' || *akey == '\n') akey++;
    if (*akey != '[') return;
    char *aend = balanced_end(akey, '[', ']');
    if (!aend) return;

    const char *sk = strstr(gAccountModelsJson, "\"availableModels\":[");
    if (!sk) return;
    sk += strlen("\"availableModels\":");
    char *sarr = (char *)sk;
    while (*sarr == ' ') sarr++;
    char *send = balanced_end(sarr, '[', ']');
    if (!send) return;
    size_t newLen = (size_t)(send - sarr), oldLen = (size_t)(aend - akey), used = strlen(line);
    if (used - oldLen + newLen >= LINE_CAP - 1) return;
    if (oldLen != newLen) memmove(akey + newLen, aend, used - (size_t)(aend - line) + 1);
    memcpy(akey, sarr, newLen);
}

static void remember_model(const char *id) {
    if (!id || !id[0] || !gLastModelFile[0]) return;
    const char *name = id;
    for (int i = 0; i < gAccountModelCount; i++)
        if (strcmp(id, gAccountModelIds[i]) == 0) { name = gAccountModelNames[i]; break; }
    path_char tmp[PATH_CAP];
#if defined(_WIN32)
    _snwprintf(tmp, PATH_CAP, L"%s.tmp-%lu", gLastModelFile, (unsigned long)GetCurrentProcessId());
#else
    snprintf(tmp, PATH_CAP, "%s.tmp-%ld", gLastModelFile, (long)getpid());
#endif
    FILE *f = path_fopen(tmp, PATH_LIT("wb"));
    if (!f) return;
    fprintf(f, "%s\t%s\n", id, name);
    int ok = fclose(f) == 0;
    if (ok) path_rename_replace(tmp, gLastModelFile); else path_delete(tmp);
}

static void json_escape(const char *in, char *out, size_t cap);

/* Persist the user's chosen model into both the last-model marker and the
   current account snapshot so other shims and worker refreshes stay in sync. */
static void persist_account_selection(const char *id) {
    if (!id || !id[0]) return;
    copy_bounded(gExplicitSessionModel, sizeof(gExplicitSessionModel), id);
    copy_bounded(gCurrentModel, sizeof(gCurrentModel), id);
    set_account_current_model(id);
    remember_model(id);
    if (!gAccountModelsFile[0]) return;

    const char *name = id;
    for (int i = 0; i < gAccountModelCount; i++)
        if (strcmp(id, gAccountModelIds[i]) == 0) { name = gAccountModelNames[i]; break; }

    FILE *f = path_fopen(gAccountModelsFile, PATH_LIT("rb"));
    if (!f) return;
    char *text = (char *)malloc(128 * 1024);
    if (!text) { fclose(f); return; }
    size_t n = fread(text, 1, 128 * 1024 - 1, f);
    fclose(f);
    text[n] = 0;

    char escName[512] = "";
    json_escape(name, escName, sizeof(escName));
    /* Replace unescaped name manually because json_escape may add quotes/backslashes. */
    char *selKey = strstr(text, "\"selectedModelName\"");
    if (selKey) {
        char *colon = strchr(selKey, ':');
        if (colon && strchr(colon, '"')) {
            char *openQ = strchr(colon, '"');
            char *endQ = openQ + 1;
            while (*endQ && *endQ != '"') { if (*endQ == '\\' && endQ[1]) endQ++; endQ++; }
            size_t oldLen = (size_t)(endQ - (openQ + 1)), newLen = strlen(escName);
            size_t used = strlen(text);
            if (used - oldLen + newLen < 128 * 1024 - 1) {
                memmove(openQ + 1 + newLen, endQ, used - (size_t)(endQ - text) + 1);
                memcpy(openQ + 1, escName, newLen);
            }
        }
    }
    if (!replace_json_string_value(text, 128 * 1024, "selectedModelId", id)) {
        free(text);
        return;
    }
    char acpCopy[sizeof(gAccountModelsJson)];
    copy_bounded(acpCopy, sizeof(acpCopy), gAccountModelsJson);
    char *acpKey = strstr(text, "\"acpModels\"");
    if (acpKey) {
        char *obj = strchr(acpKey, '{');
        char *objEnd = balanced_end(obj, '{', '}');
        if (obj && objEnd) {
            size_t oldLen = (size_t)(objEnd - obj), newLen = strlen(acpCopy), used = strlen(text);
            if (used - oldLen + newLen < 128 * 1024 - 1) {
                memmove(obj + newLen, objEnd, used - (size_t)(objEnd - text) + 1);
                memcpy(obj, acpCopy, newLen);
            }
        }
    }

    path_char tmp[PATH_CAP];
#if defined(_WIN32)
    _snwprintf(tmp, PATH_CAP, L"%s.tmp-%lu", gAccountModelsFile, (unsigned long)GetCurrentProcessId());
#else
    snprintf(tmp, PATH_CAP, "%s.tmp-%ld", gAccountModelsFile, (long)getpid());
#endif
    FILE *out = path_fopen(tmp, PATH_LIT("wb"));
    if (!out) { free(text); return; }
    size_t written = fwrite(text, 1, strlen(text), out);
    int ok = (fclose(out) == 0 && written == strlen(text));
    free(text);
    if (ok) path_rename_replace(tmp, gAccountModelsFile); else path_delete(tmp);
}

/* Locate currentValue of the model entry in gConfigOptions (lock held by caller). */
static int config_model_quotes(char **openOut, char **closeOut) {
    char *base = gConfigOptions;
    char *p = base;
    int depth = 0, inString = 0, escaped = 0;
    char *objStart = NULL;
    for (; *p; p++) {
        char c = *p;
        if (inString) {
            if (escaped) escaped = 0;
            else if (c == '\\') escaped = 1;
            else if (c == '"') inString = 0;
            continue;
        }
        if (c == '"') { inString = 1; continue; }
        if (c == '{') { if (depth == 0) objStart = p; depth++; continue; }
        if (c == '}' && depth > 0) {
            depth--;
            if (depth == 0 && objStart) {
                char *scan = objStart;
                int isModel = 0;
                while (scan < p) {
                    char *idKey = strstr(scan, "\"id\"");
                    if (!idKey || idKey >= p) break;
                    char *col = idKey + 4;
                    while (col < p && (*col == ' ' || *col == ':')) col++;
                    if (col + 7 < p && strncmp(col, "\"model\"", 7) == 0) { isModel = 1; break; }
                    scan = idKey + 4;
                }
                if (!isModel) {
                    char *cat = strstr(objStart, "\"category\":\"model\"");
                    if (cat && cat < p) isModel = 1;
                }
                if (isModel) {
                    char *cv = strstr(objStart, "\"currentValue\"");
                    if (!cv || cv >= p) return 0;
                    char *col = strchr(cv, ':');
                    if (!col || col >= p) return 0;
                    char *openQ = strchr(col, '"');
                    if (!openQ || openQ >= p) return 0;
                    char *endQ = openQ + 1;
                    while (endQ < p && *endQ != '"') { if (*endQ == '\\' && endQ[1]) endQ++; endQ++; }
                    if (endQ >= p || *endQ != '"') return 0;
                    *openOut = openQ;
                    *closeOut = endQ;
                    return 1;
                }
                objStart = NULL;
            }
        }
    }
    return 0;
}

static void config_model_current(char *out, size_t cap) {
    out[0] = 0;
    plat_lock_enter(&gStateLock);
    char *openQ = NULL, *closeQ = NULL;
    if (config_model_quotes(&openQ, &closeQ)) {
        size_t len = (size_t)(closeQ - (openQ + 1));
        if (len >= cap) len = cap - 1;
        memcpy(out, openQ + 1, len);
        out[len] = 0;
    }
    plat_lock_leave(&gStateLock);
}

static void set_config_model_value(const char *id) {
    if (!safe_json_token(id)) return;
    plat_lock_enter(&gStateLock);
    char *openQ = NULL, *closeQ = NULL;
    if (config_model_quotes(&openQ, &closeQ)) {
        size_t oldLen = (size_t)(closeQ - (openQ + 1)), newLen = strlen(id);
        size_t used = strlen(gConfigOptions);
        if (used - oldLen + newLen < sizeof(gConfigOptions) - 1) {
            memmove(openQ + 1 + newLen, closeQ, used - (size_t)(closeQ - gConfigOptions) + 1);
            memcpy(openQ + 1, id, newLen);
        }
    }
    plat_lock_leave(&gStateLock);
}

static void set_config_effort_value(const char *value) {
    if (!value || !value[0] || !safe_json_token(value)) return;
    plat_lock_enter(&gStateLock);
    char *eff = strstr(gConfigOptions, "\"id\":\"effort\"");
    if (eff) {
        char *cv = strstr(eff, "\"currentValue\":\"");
        char *opts = strstr(eff, "\"options\":[");
        if (cv && (!opts || cv < opts)) {
            char *valStart = cv + strlen("\"currentValue\":\"");
            char *closeQ = strchr(valStart, '"');
            if (closeQ) {
                size_t oldLen = (size_t)(closeQ - valStart), newLen = strlen(value);
                size_t used = strlen(gConfigOptions);
                if (used - oldLen + newLen < sizeof(gConfigOptions) - 1) {
                    memmove(valStart + newLen, closeQ, used - (size_t)(closeQ - gConfigOptions) + 1);
                    memcpy(valStart, value, newLen);
                }
            }
        }
    }
    plat_lock_leave(&gStateLock);
}

/* Model family matcher for account_model_id_known / fallback below. */
static int account_model_id_known(const char *id) {
    if (!id || !id[0]) return 0;
    for (int i = 0; i < gAccountModelCount; i++)
        if (strcmp(id, gAccountModelIds[i]) == 0) return 1;
    return 0;
}

static void fallback_account_model(char *out, size_t cap) {
    out[0] = 0;
    if (gCurrentModel[0] && (gAccountModelCount == 0 || account_model_id_known(gCurrentModel))) {
        copy_bounded(out, cap, gCurrentModel);
        return;
    }
    /* Prefer the model the live CLI session is actually running on (observed from
       configOptions), then the account's selected model from the snapshot. */
    char live[MODEL_ID_LEN] = "";
    config_model_current(live, sizeof(live));
    if (live[0] && (gAccountModelCount == 0 || account_model_id_known(live))) {
        copy_bounded(out, cap, live);
        return;
    }
    char cur[MODEL_ID_LEN] = "";
    if (json_string(gAccountModelsJson, "currentModelId", cur, sizeof(cur)) && cur[0] &&
        (gAccountModelCount == 0 || account_model_id_known(cur))) {
        copy_bounded(out, cap, cur);
        return;
    }
    if (gAccountModelCount > 0) {
        copy_bounded(out, cap, gAccountModelIds[0]);
        return;
    }
    if (gModel[0] && strcmp(gModel, "-") != 0) copy_bounded(out, cap, gModel);
}

static unsigned long long fnv1a_hash(const char *text) {
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        h ^= (unsigned long long)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

static void resolve_remembered_model(void) {
    char lastId[MODEL_ID_LEN] = "", lastName[MODEL_ID_LEN] = "";
    if (gLastModelFile[0]) {
        FILE *lf = path_fopen(gLastModelFile, PATH_LIT("rb"));
        if (lf) {
            char line[256] = "";
            if (fgets(line, sizeof(line), lf)) {
                char *tab = strchr(line, '\t');
                if (tab) {
                    *tab = 0;
                    char *end = tab + 1 + strcspn(tab + 1, "\r\n");
                    *end = 0;
                    copy_bounded(lastId, sizeof(lastId), line);
                    copy_bounded(lastName, sizeof(lastName), tab + 1);
                }
            }
            fclose(lf);
        }
    }
    char resolved[MODEL_ID_LEN] = "";
    gCurrentModel[0] = 0;
    if (gAccountModelCount <= 0) {
        return;
    }
    if (lastId[0] && (account_model_resolve(lastId, resolved, sizeof(resolved)) ||
                      (lastName[0] && account_model_resolve(lastName, resolved, sizeof(resolved))))) {
        copy_bounded(gCurrentModel, sizeof(gCurrentModel), resolved);
        return;
    }
    if (lastId[0]) {
        fallback_account_model(resolved, sizeof(resolved));
        if (resolved[0]) copy_bounded(gCurrentModel, sizeof(gCurrentModel), resolved);
    }
}

static void reload_account_models_if_changed(int force) {
    if (!gAccountModelsFile[0]) return;
    long long now = plat_now_ms();
    if (!force && gAccountModelLastCheckMs > 0 && now - gAccountModelLastCheckMs < 400) return;
    gAccountModelLastCheckMs = now;

    char hash[17] = "0";
    FILE *f = path_fopen(gAccountModelsFile, PATH_LIT("rb"));
    if (f) {
        char *raw = (char *)malloc(128 * 1024);
        if (raw) {
            size_t n = fread(raw, 1, 128 * 1024 - 1, f);
            raw[n] = 0;
            snprintf(hash, sizeof(hash), "%llx", fnv1a_hash(raw));
            free(raw);
        }
        fclose(f);
    }
    if (!force && strcmp(hash, gAccountModelFileHash) == 0) return;
    copy_bounded(gAccountModelFileHash, sizeof(gAccountModelFileHash), hash);

    char prevUser[64];
    copy_bounded(prevUser, sizeof(prevUser), gAccountModelUserId);
    load_account_model_state();
    if (gAccountModelCount <= 0 || !gAccountModelsJson[0]) {
        gCurrentModel[0] = 0;
        if (prevUser[0]) note("account model snapshot removed; model pin released");
        return;
    }
    if (strcmp(prevUser, gAccountModelUserId) != 0) {
        gExplicitSessionModel[0] = 0;
        gCurrentModel[0] = 0;
        note("account model snapshot userId changed; remapping model for new account");
        resolve_remembered_model();
        return;
    }
    if (gExplicitSessionModel[0]) {
        char resolved[MODEL_ID_LEN] = "";
        if (account_model_resolve(gExplicitSessionModel, resolved, sizeof(resolved))) {
            copy_bounded(gCurrentModel, sizeof(gCurrentModel), resolved);
        } else {
            gExplicitSessionModel[0] = 0;
            gCurrentModel[0] = 0;
        }
    } else if (gCurrentModel[0] && !account_model_id_known(gCurrentModel)) {
        gCurrentModel[0] = 0;
        resolve_remembered_model();
    }
}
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
    copy_bounded(gShimWrittenEffort, sizeof(gShimWrittenEffort), value);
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

/* Before a prompt, make sure the session uses the model the user last chose for
   this account (official `session/new` otherwise resets to account default). */
static void apply_model(void) {
    reload_account_models_if_changed(0);
    if (!gCurrentModel[0] || strcmp(gCurrentModel, "-") == 0 || !gSessionId[0] || !safe_json_token(gCurrentModel)) return;
    char cur[128] = "";
    config_model_current(cur, sizeof(cur));
    if (cur[0] && strcmp(cur, gCurrentModel) == 0) return;

    gSynthetic++;
    char forward[512];
    snprintf(forward, sizeof(forward),
             "{\"jsonrpc\":\"2.0\",\"id\":\"shim-m-%d\",\"method\":\"session/set_config_option\","
             "\"params\":{\"configId\":\"model\",\"sessionId\":\"%s\",\"value\":\"%s\"}}",
             gSynthetic, gSessionId, gCurrentModel);
    InterlockedExchange(&gSyntheticConfigReply, 0);
    enqueue_line(forward);
    for (int i = 0; i < 150; i++) {
        if (InterlockedCompareExchange(&gSyntheticConfigReply, 1, 1) == 1) break;
        plat_sleep_ms(10);
    }
    char msg[160];
    snprintf(msg, sizeof(msg), "session model -> %s", gCurrentModel);
    note(msg);
}

/* Sync this session's explicit target effort before each prompt. Only an effort.txt
   edit made AFTER this shim process started is treated as a live panel override.
   The value already on disk at process start belongs to older sessions and must not
   override a new session's own effort (e.g. Orca --effort matching the CLI session
   default, where Orca intentionally sends no session/set_config_option for effort). */
static void apply_effort(void) {
    if (gSessionId[0] == 0) return;
    char desired[32] = "", target[32] = "", current[32] = "", fileEffort[32] = "";
    read_effort_file(fileEffort, sizeof(fileEffort));
    if (fileEffort[0] && strcmp(fileEffort, gShimWrittenEffort) != 0) {
        copy_bounded(desired, sizeof(desired), fileEffort);
        copy_bounded(gShimWrittenEffort, sizeof(gShimWrittenEffort), fileEffort);
    } else if (gSessionEffort[0]) {
        copy_bounded(desired, sizeof(desired), gSessionEffort);
    } else {
        /* No explicit target for this session: keep what session/new or Orca set. */
        return;
    }
    if (desired[0] == 0) return;
    for (size_t i = 0; desired[i]; i++) {
        if (desired[i] >= 'A' && desired[i] <= 'Z') desired[i] = (char)(desired[i] + 32);
    }
    if (strcmp(desired, "auto") == 0 || effort_rank(desired) < 0) return;
    if (!pick_effort(desired, target, sizeof(target))) return;
    if (gConfigOptions[0] == '[') {
        char *eff = strstr(gConfigOptions, "\"id\":\"effort\"");
        if (eff && json_string(eff, "currentValue", current, sizeof(current)) && strcmp(current, target) == 0) return;
    }

    gSynthetic++;
    char forward[512];
    snprintf(forward, sizeof(forward),
             "{\"jsonrpc\":\"2.0\",\"id\":\"shim-e-%d\",\"method\":\"session/set_config_option\","
             "\"params\":{\"configId\":\"effort\",\"sessionId\":\"%s\",\"value\":\"%s\"}}",
             gSynthetic, gSessionId, target);
    copy_bounded(gLastSynthEffort, sizeof(gLastSynthEffort), target);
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

static void model_req_add(const char *id, int kind, const char *model) {
    if (!id || !id[0]) return;
    plat_lock_enter(&gStateLock);
    for (int i = 0; i < MODEL_REQ_CAP; i++) {
        if (!gModelReq[i].id[0]) {
            snprintf(gModelReq[i].id, sizeof(gModelReq[i].id), "%s", id);
            gModelReq[i].kind = kind;
            copy_bounded(gModelReq[i].model, sizeof(gModelReq[i].model), model);
            break;
        }
    }
    plat_lock_leave(&gStateLock);
}

static int model_req_take(const char *id, char *model, size_t modelCap) {
    int kind = 0;
    if (!id || !id[0]) return 0;
    plat_lock_enter(&gStateLock);
    for (int i = 0; i < MODEL_REQ_CAP; i++) {
        if (gModelReq[i].id[0] && strcmp(gModelReq[i].id, id) == 0) {
            kind = gModelReq[i].kind;
            copy_bounded(model, modelCap, gModelReq[i].model);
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

/* Upsert (replace by "id" or append) one configOption object in a JSON array buffer. */
static void upsert_config_entry(char *cfg, size_t cap, const char *id, const char *entry) {
    char needle[80];
    snprintf(needle, sizeof(needle), "\"id\":\"%s\"", id);
    char *open = strchr(cfg, '[');
    if (!open) return;
    char *p = open + 1, *objStart = NULL;
    int depth = 0, inStr = 0, esc = 0;
    for (; *p; p++) {
        char c = *p;
        if (inStr) {
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"') inStr = 0;
            continue;
        }
        if (c == '"') { inStr = 1; continue; }
        if (c == '{') { if (depth == 0) objStart = p; depth++; continue; }
        if (c == '}' && depth > 0) {
            depth--;
            if (depth == 0 && objStart) {
                char *scan = objStart, *found = NULL;
                while (scan < p) {
                    char *m = strstr(scan, needle);
                    if (!m || m >= p) break;
                    found = m;
                    break;
                }
                if (found) {
                    size_t objLen = (size_t)(p - objStart) + 1, newLen = strlen(entry);
                    size_t used = strlen(cfg), off = (size_t)(objStart - cfg);
                    if (used - objLen + newLen < cap) {
                        memmove(cfg + off + newLen, cfg + off + objLen, used - (off + objLen) + 1);
                        memcpy(cfg + off, entry, newLen);
                    }
                    return;
                }
                objStart = NULL;
            }
        }
    }
    char *closeB = strrchr(cfg, ']');
    if (!closeB) return;
    char *tail = closeB;
    while (tail > open + 1 && (tail[-1] == ' ' || tail[-1] == '\t')) tail--;
    const char *sep = (tail > open + 1 && tail[-1] != '[') ? "," : "";
    size_t used = strlen(cfg), sepLen = strlen(sep), entryLen = strlen(entry);
    size_t off = (size_t)(tail - cfg);
    if (used + sepLen + entryLen < cap) {
        memmove(cfg + off + sepLen + entryLen, cfg + off, used - off + 1);
        if (sepLen) memcpy(cfg + off, sep, sepLen);
        memcpy(cfg + off + sepLen, entry, entryLen);
    }
}

static int mode_value_in(const char *value, const char *const *list, size_t n) {
    for (size_t i = 0; i < n; i++) if (strcmp(value, list[i]) == 0) return 1;
    return 0;
}

static void append_select_opt(char *opts, size_t cap, const char *value) {
    size_t used = strlen(opts);
    if (used > 0) {
        if (used + 1 < cap) { opts[used] = ','; opts[used + 1] = 0; used++; }
        else return;
    }
    snprintf(opts + used, cap - used, "{\"value\":\"%s\",\"name\":\"%s\",\"description\":\"\"}", value, value);
}

static void format_mode_entries(char *modeBuf, size_t modeCap, char *permBuf, size_t permCap) {
    static const char *const baseModes[] = { "default", "plan", "auto", "yolo", "bypass_permissions" };
    static const char *const basePerms[] = { "off", "auto", "on" };
    char escMode[64] = "", escPerm[64] = "", opts[640] = "", popts[320] = "";
    json_escape(gModeReply[0] ? gModeReply : "auto", escMode, sizeof(escMode));
    json_escape(gPermMode[0] ? gPermMode : "auto", escPerm, sizeof(escPerm));
    for (size_t i = 0; i < sizeof(baseModes) / sizeof(baseModes[0]); i++) append_select_opt(opts, sizeof(opts), baseModes[i]);
    if (!mode_value_in(gModeReply, baseModes, sizeof(baseModes) / sizeof(baseModes[0])))
        append_select_opt(opts, sizeof(opts), escMode);
    for (size_t i = 0; i < sizeof(basePerms) / sizeof(basePerms[0]); i++) append_select_opt(popts, sizeof(popts), basePerms[i]);
    if (!mode_value_in(gPermMode, basePerms, sizeof(basePerms) / sizeof(basePerms[0])))
        append_select_opt(popts, sizeof(popts), escPerm);
    snprintf(modeBuf, modeCap,
             "{\"type\":\"select\",\"id\":\"mode\",\"name\":\"Mode\",\"description\":\"Permission mode\","
             "\"category\":\"mode\",\"currentValue\":\"%s\",\"options\":[%s]}", escMode, opts);
    snprintf(permBuf, permCap,
             "{\"type\":\"select\",\"id\":\"allow_all\",\"name\":\"Permissions\",\"description\":\"Permission mode\","
             "\"category\":\"permissions\",\"currentValue\":\"%s\",\"options\":[%s]}", escPerm, popts);
}

static void ensure_cached_mode_entries(void) {
    char modeEntry[1024], permEntry[1024];
    format_mode_entries(modeEntry, sizeof(modeEntry), permEntry, sizeof(permEntry));
    plat_lock_enter(&gStateLock);
    upsert_config_entry(gConfigOptions, sizeof(gConfigOptions), "mode", modeEntry);
    upsert_config_entry(gConfigOptions, sizeof(gConfigOptions), "allow_all", permEntry);
    plat_lock_leave(&gStateLock);
}

static void config_snapshot_with_modes(char *out, size_t cap) {
    ensure_cached_mode_entries();
    plat_lock_enter(&gStateLock);
    snprintf(out, cap, "%s", (gConfigOptions[0] == '[') ? gConfigOptions : "[]");
    plat_lock_leave(&gStateLock);
}

static void replace_config_options_in_line(char *line, const char *newCfg) {
    char *key = strstr(line, "\"configOptions\"");
    if (!key) return;
    char *col = strchr(key + strlen("\"configOptions\""), ':');
    if (!col) return;
    char *openB = strchr(col, '[');
    if (!openB) return;
    char *p = openB, *closeB = NULL;
    int depth = 0, inStr = 0, esc = 0;
    for (; *p; p++) {
        char c = *p;
        if (inStr) {
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"') inStr = 0;
            continue;
        }
        if (c == '"') { inStr = 1; continue; }
        if (c == '[') depth++;
        else if (c == ']') { depth--; if (depth == 0) { closeB = p; break; } }
    }
    if (!closeB) return;
    size_t used = strlen(line), newLen = strlen(newCfg);
    size_t off = (size_t)(openB - line), oldSpan = (size_t)(closeB - openB) + 1;
    if (used - oldSpan + newLen < LINE_CAP - 1) {
        memmove(line + off + newLen, line + off + oldSpan, used - (off + oldSpan) + 1);
        memcpy(line + off, newCfg, newLen);
    }
}

/* Native set_config_option replies must carry configOptions for Orca's callback;
   when the CLI answers {} instead, fill it from our cached configOptions. Returns 1
   if it already forwarded `line` to Orca. */
static int forward_filled_config_reply(char *line) {
    if (strstr(line, "\"configOptions\"")) return 0;
    char *key = strstr(line, "\"result\"");
    if (!key) return 0;
    char *col = strchr(key + strlen("\"result\""), ':');
    if (!col) return 0;
    char *openB = strchr(col, '{');
    if (!openB) return 0;
    char *closeB = openB + 1;
    while (*closeB == ' ' || *closeB == '\t') closeB++;
    if (*closeB != '}') return 0; /* only fill an empty result object */
    char cfg[sizeof(gConfigOptions)];
    config_snapshot_with_modes(cfg, sizeof(cfg));
    if (strcmp(cfg, "[]") == 0) return 0;
    size_t insLen = strlen(cfg) + 32;
    char *ins = (char *)malloc(insLen);
    if (!ins) return 0;
    snprintf(ins, insLen, "{\"configOptions\":%s}", cfg);
    size_t used = strlen(line), n = strlen(ins);
    size_t off = (size_t)(openB - line), oldSpan = (size_t)(closeB - openB) + 1;
    if (used - oldSpan + n >= LINE_CAP - 1) { free(ins); return 0; }
    memmove(line + off + n, line + off + oldSpan, used - (off + oldSpan) + 1);
    memcpy(line + off, ins, n);
    free(ins);
    out_line(line);
    plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", line); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
    return 1;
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
    if (model[0] && strcmp(gCurrentModel, model) == 0) gCurrentModel[0] = 0;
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
    char method[64] = "", configId[32] = "";
    json_string(line, "method", method, sizeof(method));
    json_string(line, "configId", configId, sizeof(configId));
    int isModelOption = strcmp(method, "session/set_config_option") == 0 && strcmp(configId, "model") == 0;
    int isSetModel = strcmp(method, "session/set_model") == 0;
    if (isModelOption || isSetModel) {
        int kind = isModelOption ? 1 : 2;
        const char *field = isModelOption ? "value" : "modelId";
        char id[64] = "", raw[MODEL_ID_LEN] = "", resolved[MODEL_ID_LEN] = "", target[MODEL_ID_LEN] = "";
        request_id(line, id, sizeof(id));
        json_string(line, field, raw, sizeof(raw));
        if (raw[0] && account_model_resolve(raw, resolved, sizeof(resolved))) {
            copy_bounded(target, sizeof(target), resolved);
        } else if (raw[0] && gAccountModelCount > 0) {
            /* Stale/foreign model id from before an account switch: map it to a
               valid model on the current account rather than returning -32602. */
            fallback_account_model(target, sizeof(target));
            if (target[0]) {
                char msg[240];
                snprintf(msg, sizeof(msg), "remapped unavailable model '%.80s' to current account model '%.80s'", raw, target);
                note(msg);
            }
        } else {
            copy_bounded(target, sizeof(target), raw);
        }
        if (target[0] && strcmp(target, raw) != 0) {
            replace_json_string_value(line, LINE_CAP, field, target);
        }
        model_req_add(id, kind, target);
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
        if (id[0]) model_req_add(id, 3, NULL);
        note("session/delete forwarded to CLI");
        return 0;
    }
    if (strstr(line, "session/set_config_option")) {
        char config[64] = "", value[32] = "";
        json_string(line, "configId", config, sizeof(config));
        json_string(line, "value", value, sizeof(value));
        if (strcmp(config, "effort") == 0 && effort_rank(value) >= 0) {
            char reqId[64] = "";
            request_id(line, reqId, sizeof(reqId));
            copy_bounded(gSessionEffort, sizeof(gSessionEffort), value);
            write_effort_file(value);
            if (reqId[0]) model_req_add(reqId, 4, value); /* kind 4 = native effort: backfill configOptions if needed */
            char msg[64];
            snprintf(msg, sizeof(msg), "native effort -> %s", value);
            note(msg);
            return 0;
        }
    }

    char modeCfgId[32] = "";
    if (strstr(line, "session/set_config_option")) json_string(line, "configId", modeCfgId, sizeof(modeCfgId));
    if (strstr(line, "session/set_config_option") &&
        (strcmp(modeCfgId, "mode") == 0 || strcmp(modeCfgId, "allow_all") == 0)) {
        int isPerm = strcmp(modeCfgId, "allow_all") == 0;
        char sid[128] = "", id[64] = "", value[64] = "";
        json_string(line, "sessionId", sid, sizeof(sid));
        request_id(line, id, sizeof(id));
        json_string(line, "value", value, sizeof(value));

        /* Echo the exact requested ACP value in configOptions.currentValue (Orca
           verifies currentValue === requestedValue); keep gMode as the internal
           permission category (auto-allow permission prompts only in auto). */
        char shortVal[32] = "";
        copy_bounded(shortVal, sizeof(shortVal), value);
        const char *echoVal = (shortVal[0] && safe_json_token(shortVal)) ? shortVal : (isPerm ? "auto" : "default");
        if (isPerm) copy_bounded(gPermMode, sizeof(gPermMode), echoVal);
        else copy_bounded(gModeReply, sizeof(gModeReply), echoVal);

        const char *mode = "bypass_permissions";
        if (strcmp(value, "plan") == 0) {
            mode = "plan";
            snprintf(gMode, sizeof(gMode), "plan");
        } else if (strcmp(value, "default") == 0 || strcmp(value, "ask") == 0 || strcmp(value, "off") == 0) {
            mode = "default";
            snprintf(gMode, sizeof(gMode), "default");
        } else {
            mode = "bypass_permissions";
            snprintf(gMode, sizeof(gMode), "auto");
        }

        if (sid[0]) snprintf(gSessionId, sizeof(gSessionId), "%s", sid);
        gSynthetic++;
        char forward[512];
        snprintf(forward, sizeof(forward),
                 "{\"jsonrpc\":\"2.0\",\"id\":\"shim-mode-%d\",\"method\":\"session/set_mode\","
                 "\"params\":{\"sessionId\":\"%s\",\"modeId\":\"%s\"}}",
                 gSynthetic, sid[0] ? sid : gSessionId, mode);
        InterlockedExchange(&gSyntheticConfigReply, 0);
        enqueue_line(forward);
        /* Answer Orca only after Doubao really switched the mode; replying first
           makes the very next prompt land as "session busy". */
        for (int i = 0; i < 200; i++) {
            if (InterlockedCompareExchange(&gSyntheticConfigReply, 1, 1) == 1) break;
            plat_sleep_ms(10);
        }

        char replyConfig[9000];
        config_snapshot_with_modes(replyConfig, sizeof(replyConfig));
        const char *replyId = id[0] ? id : "3";
        size_t replyCap = strlen(replyId) + strlen(replyConfig) + 64;
        char *reply = (char *)malloc(replyCap);
        if (!reply) {
            send_error(replyId, "shim could not allocate a configuration response");
            if (id[0]) pending_done(id);
            return 1;
        }
        snprintf(reply, replyCap,
                 "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"configOptions\":%s}}",
                 replyId, replyConfig);
        out_line(reply);
        plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", reply); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
        free(reply);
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
            char *copy = (char *)malloc(strlen(line) + 1);
            if (copy) {
                strcpy(copy, line);
                /* gLastPromptLine/gLastPromptId are also stolen by the
                   downstream thread (RECOVER); the swap must be atomic or the
                   two threads can free the same buffer. */
                plat_lock_enter(&gStateLock);
                free(gLastPromptLine);
                gLastPromptLine = copy;
                snprintf(gLastPromptId, sizeof(gLastPromptId), "%s", pid);
                plat_lock_leave(&gStateLock);
            }
        }
        apply_model();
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
    wchar_t *out = (wchar_t *)malloc((cap + 2) * sizeof(wchar_t));
    if (!out) { FreeEnvironmentStringsW(env); return NULL; }
    size_t used = 0;
    int stripped = 0;
    for (wchar_t *p = env; *p; p += wcslen(p) + 1) {
        int drop = 0;
        for (size_t k = 0; k < sizeof(kStripEnv) / sizeof(kStripEnv[0]); k++) {
            size_t n = wcslen(kStripEnv[k]);
            if (_wcsnicmp(p, kStripEnv[k], n) == 0 && p[n] == L'=') { drop = 1; break; }
        }
        if (drop) { stripped++; continue; }
        size_t len = wcslen(p) + 1;
        memcpy(out + used, p, len * sizeof(wchar_t));
        used += len;
    }
    out[used] = 0;
    FreeEnvironmentStringsW(env);
    if (stripped) {
        char msg[96];
        snprintf(msg, sizeof(msg), "WATCHDOG stripped %d caller-identity env vars", stripped);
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
    if (strlen(line) + add >= LINE_CAP - 1) return; /* in-place growth must stay in bounds */
    memmove(end + add, end, strlen(end) + 1);
    char *w = end;
    if (need_comma) *w++ = ',';
    memcpy(w, entry, strlen(entry));
}

/* Insert a "mode" config option when Doubao does not advertise one. Orca's
   Kimi adapter reads this option to decide whether the child's permission
   mode matches the launch mode; without it the child is evicted as
   outgrown before the first prompt. */
static void ensure_mode_entry(char *line) {
    if (!strstr(line, "\"configOptions\"")) return;
    char cfg[sizeof(gConfigOptions)];
    config_snapshot_with_modes(cfg, sizeof(cfg));
    replace_config_options_in_line(line, cfg);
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
            if ((size_t)(end - line) + newlen >= LINE_CAP - 1) break; /* in-place growth must stay in bounds */
            memmove(val + newlen, end, strlen(end) + 1);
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
    /* gRecPrompt is malloc(strlen(line)+1): an id that grows must not run
       past the buffer end (heap metadata corruption -> 0xC0000374). */
    if (strlen(newId) > (size_t)(e - v)) return;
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
    /* Must be cleared per line: notification lines (session/update) carry no
       id, and a stale id left in this stack buffer matches the shim-m- /
       shim-e- / shim-mode- branches below, swallowing every streamed chunk
       after a synthetic reply -- Orca then sees the turn end with no text. */
    char id[64] = "";
    if (request_id(line, id, sizeof(id))) pending_done(id);
    /* Consume the tracked request kind once per reply (1/2 = model, 3 = delete). */
    char requestedModel[MODEL_ID_LEN] = "";
    int reqKind = id[0] ? model_req_take(id, requestedModel, sizeof(requestedModel)) : 0;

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
    if (gRecStage == 0 && strstr(line, "\"error\"") && strstr(line, "-32002") && id[0]) {
        char sid[128] = "";
        json_string(line, "sessionId", sid, sizeof(sid));
        if (!sid[0]) snprintf(sid, sizeof(sid), "%s", gSessionId);
        /* Steal the stash atomically: the relay thread frees it on the next
           prompt, so check-and-take must happen under the same lock. */
        int stolen = 0;
        plat_lock_enter(&gStateLock);
        if (gLastPromptLine && strcmp(id, gLastPromptId) == 0 && sid[0] && gCwd[0]) {
            gRecStage = 1;
            snprintf(gRecOrcaId, sizeof(gRecOrcaId), "%s", id);
            snprintf(gRecSid, sizeof(gRecSid), "%s", sid);
            gRecPrompt = gLastPromptLine; gLastPromptLine = NULL; gLastPromptId[0] = 0;
            stolen = 1;
        }
        plat_lock_leave(&gStateLock);
        if (stolen) {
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
    if (strstr(line, "\"error\"") &&
        (strstr(line, "Unknown model") || strstr(line, "unknown model") ||
         strstr(line, "Invalid model") || strstr(line, "invalid model") ||
         strstr(line, "不支持此模型")) && id[0] &&
        (reqKind == 1 || reqKind == 2)) {
        int kind = reqKind;
        if (kind) {
            char reply[9000];
            if (kind == 1) {
                char cfgSnap[sizeof(gConfigOptions)];
                plat_lock_enter(&gStateLock);
                snprintf(cfgSnap, sizeof(cfgSnap), "%s", gConfigOptions[0] == '[' ? gConfigOptions : "[]");
                plat_lock_leave(&gStateLock);
                snprintf(reply, sizeof(reply),
                         "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"configOptions\":%s}}",
                         id, cfgSnap);
            } else {
                snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}", id);
            }
            out_line(reply);
            plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", reply); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
            note("CLI rejected the model (Unknown/Invalid model), kept the current one");
            return;
        }
    }
    if (!strstr(line, "\"error\"")) {
        if ((reqKind == 1 || reqKind == 2) && requestedModel[0]) {
            persist_account_selection(requestedModel);
            if (strstr(line, "\"configOptions\"")) capture_config_options(line);
            set_config_model_value(requestedModel);
            if (reqKind == 2 && gSessionId[0]) {
                char cfgSnap[sizeof(gConfigOptions)];
                config_snapshot_with_modes(cfgSnap, sizeof(cfgSnap));
                char update[9000];
                snprintf(update, sizeof(update),
                         "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
                         "\"update\":{\"sessionUpdate\":\"config_option_update\",\"configOptions\":%s}}}",
                         gSessionId, cfgSnap);
                out_line(update);
            }
        } else if (reqKind == 4 && requestedModel[0]) {
            if (strstr(line, "\"configOptions\"")) capture_config_options(line);
            set_config_effort_value(requestedModel);
        }
        if ((reqKind == 1 || reqKind == 2 || reqKind == 4) &&
            (reqKind == 2 || requestedModel[0]) &&
            forward_filled_config_reply(line)) {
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
    if (strncmp(id, "shim-m-", 7) == 0) {
        InterlockedExchange(&gSyntheticConfigReply, 1);
        if (!strstr(line, "\"error\"")) {
            capture_config_options(line);
            if (gCurrentModel[0]) set_config_model_value(gCurrentModel);
            char cfgSnap[sizeof(gConfigOptions)];
            config_snapshot_with_modes(cfgSnap, sizeof(cfgSnap));
            if (gSessionId[0]) {
                char update[9000];
                snprintf(update, sizeof(update),
                         "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
                         "\"update\":{\"sessionUpdate\":\"config_option_update\",\"configOptions\":%s}}}",
                         gSessionId, cfgSnap);
                out_line(update);
            }
        } else {
            note("WATCHDOG session model sync rejected by CLI; releasing model pin");
            gCurrentModel[0] = 0;
            gExplicitSessionModel[0] = 0;
        }
        return;
    }
    if (strncmp(id, "shim-e-", 7) == 0) {
        InterlockedExchange(&gSyntheticConfigReply, 1);
        { char msg[256]; snprintf(msg, sizeof(msg), "effort reply: %.200s", line); note(msg); }
        if (!strstr(line, "\"error\"")) {
            capture_config_options(line);
            if (gLastSynthEffort[0]) set_config_effort_value(gLastSynthEffort);
            char cfgSnap[sizeof(gConfigOptions)];
            config_snapshot_with_modes(cfgSnap, sizeof(cfgSnap));
            if (gSessionId[0] != 0) {
                char update[9000];
                snprintf(update, sizeof(update),
                         "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
                         "\"update\":{\"sessionUpdate\":\"config_option_update\",\"configOptions\":%s}}}",
                         gSessionId, cfgSnap);
                out_line(update);
                plat_lock_enter(&gLogLock); if (gLogOut) { fprintf(gLogOut, "[shim->orca] %s\n", update); fflush(gLogOut); }; plat_lock_leave(&gLogLock);
            }
        }
        return;
    }
    if (strncmp(id, "shim-mode-", 10) == 0) {
        InterlockedExchange(&gSyntheticConfigReply, 1);
        { char msg[256]; snprintf(msg, sizeof(msg), "mode reply: %.200s", line); note(msg); }
        /* Mode changes have no configOptions and must not publish a stale update:
           the direct set_config_option reply to Orca already carries mode entries. */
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
    apply_account_models(line);
    /* Never latch the CLI's session default into gCurrentModel: an empty target
       means "no explicit model requested", not "pin whatever the CLI defaulted to". */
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
    char configuredModel[sizeof(gModel)] = "";
    load_account_model_state();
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
                if (i > 0 && i < sizeof(configuredModel)) snprintf(configuredModel, sizeof(configuredModel), "%s", line);
            }
            fclose(m);
        }
        snprintf(gAccountGenerationFile, sizeof(gAccountGenerationFile), "%sdoubao-acp-account-generation.txt", dir);
        FILE *generation = fopen(gAccountGenerationFile, "rb");
        if (generation) {
            if (!fgets(gAccountGeneration, sizeof(gAccountGeneration), generation)) gAccountGeneration[0] = 0;
            fclose(generation);
        }
    }
    char *env;
    if ((env = getenv("DOUBAO_ACP_WARN_MS")) != NULL) { unsigned long v = strtoul(env, NULL, 10); if (v >= 5000) gWarnMs = (DWORD)v; }
    if ((env = getenv("DOUBAO_ACP_ABORT_MS")) != NULL) { unsigned long v = strtoul(env, NULL, 10); if (v == 0 || v >= 10000) gAbortMs = (DWORD)v; }
    if ((env = getenv("DOUBAO_ACP_REQUEST_MS")) != NULL) { unsigned long v = strtoul(env, NULL, 10); if (v >= 5000) gReqMs = (DWORD)v; }
    if ((env = getenv("DOUBAO_ACP_MODEL")) != NULL && env[0] && strlen(env) < sizeof(configuredModel))
        snprintf(configuredModel, sizeof(configuredModel), "%s", env);
    resolve_remembered_model();
    if (configuredModel[0]) {
        char resolved[sizeof(gModel)] = "";
        if (strcmp(configuredModel, "-") == 0) {
            snprintf(gModel, sizeof(gModel), "-");
            gCurrentModel[0] = 0;
        } else if (gAccountModelCount == 0 || account_model_resolve(configuredModel, resolved, sizeof(resolved))) {
            snprintf(gModel, sizeof(gModel), "%s", resolved[0] ? resolved : configuredModel);
            if (gModel[0] && strcmp(gModel, "-") != 0) copy_bounded(gCurrentModel, sizeof(gCurrentModel), gModel);
        } else {
            char msg[240];
            snprintf(msg, sizeof(msg),
                     "WATCHDOG configured model '%.96s' is unavailable for this account; using remembered model or CLI default",
                     configuredModel);
            note(msg);
        }
    }
    if (gCurrentModel[0]) set_account_current_model(gCurrentModel);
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
    /* Treat effort.txt left on disk before this process started as baseline (older
       sessions' value), not as a fresh panel edit for sessions started later. */
    read_effort_file(gShimWrittenEffort, sizeof(gShimWrittenEffort));
    init_account_model_files();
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

    /* Accept explicit --model and --effort launch flags when a caller invokes the
       shim with model arguments (e.g. direct CLI or a slot that forwards them). */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *modelVal = NULL;
        if (strcmp(a, "--model") == 0 && i + 1 < argc) modelVal = argv[++i];
        else if (strncmp(a, "--model=", 8) == 0 && a[8]) modelVal = a + 8;
        if (modelVal) {
#if defined(_WIN32)
            _putenv_s("DOUBAO_ACP_MODEL", modelVal);
#else
            setenv("DOUBAO_ACP_MODEL", modelVal, 1);
#endif
            continue;
        }
        const char *effVal = NULL;
        if ((strcmp(a, "--effort") == 0 || strcmp(a, "--reasoning-effort") == 0) && i + 1 < argc) effVal = argv[++i];
        else if (strncmp(a, "--effort=", 9) == 0 && a[9]) effVal = a + 9;
        else if (strncmp(a, "--reasoning-effort=", 19) == 0 && a[19]) effVal = a + 19;
        if (effVal && effVal[0]) {
            char effLow[32];
            size_t k = 0;
            for (; effVal[k] && k < sizeof(effLow) - 1; k++) {
                char c = effVal[k];
                effLow[k] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
            }
            effLow[k] = 0;
            if (effort_rank(effLow) >= 0) {
                copy_bounded(gSessionEffort, sizeof(gSessionEffort), effLow);
                write_effort_file(effLow);
            }
        }
    }

    load_watchdog_config();

    if (has_flag(argc, argv, "--version") || has_flag(argc, argv, "-v")) {
        if (gAccountModelFingerprint[0])
            printf("kimi, version 2.5.1+doubao.%.12s\n", gAccountModelFingerprint);
        else
            printf("kimi, version 2.5.1\n");
        return 0;
    }
    if (has_flag(argc, argv, "--help") || has_flag(argc, argv, "-h")) {
        printf("usage: kimi [acp]\n");
        return 0;
    }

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
