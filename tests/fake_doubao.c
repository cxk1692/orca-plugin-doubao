#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#endif

static int ensure_dir(const char *path) {
#ifdef _WIN32
    return _mkdir(path) == 0 || errno == EEXIST;
#else
    return mkdir(path, 0700) == 0 || errno == EEXIST;
#endif
}

/* In profile mode the fake CLI stores its login state under the inherited
   LOCALAPPDATA, mirroring how the real CLI isolates account data. */
static int auth_path(char *out, size_t cap) {
    const char *profile = getenv("FAKE_PROFILE_AUTH");
    if (profile && profile[0]) {
        const char *local = getenv("LOCALAPPDATA");
        if (!local || !local[0]) return 0;
        snprintf(out, cap, "%s/doubao_cli/fake-auth", local);
        return 1;
    }
    const char *auth = getenv("FAKE_AUTH_FILE");
    if (!auth || !auth[0]) { out[0] = 0; return 0; }
    snprintf(out, cap, "%s", auth);
    return 1;
}

static int ensure_auth_parent(const char *path) {
    if (!getenv("FAKE_PROFILE_AUTH")) return 1;
    char dir[4096];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash) return 1;
    *slash = 0;
    return ensure_dir(dir);
}

static void auth_user(char *out, size_t cap, const char *path) {
    const char *envUser = getenv("FAKE_AUTH_USER_ID");
    snprintf(out, cap, "%s", envUser && envUser[0] ? envUser : "42");
    if (getenv("FAKE_PROFILE_AUTH")) {
        FILE *f = fopen(path, "rb");
        if (f) {
            char stored[128] = "";
            if (fgets(stored, sizeof(stored), f)) {
                size_t n = strlen(stored);
                while (n > 0 && (stored[n - 1] == '\n' || stored[n - 1] == '\r' || stored[n - 1] == ' ')) stored[--n] = 0;
                if (n > 0) snprintf(out, cap, "%s", stored);
            }
            fclose(f);
        }
    }
}

static int file_exists(const char *path) {
    if (!path || !path[0]) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static int copy_file(const char *source, const char *target) {
    FILE *in = fopen(source, "rb");
    FILE *out;
    char buffer[4096];
    size_t count;
    if (!in) return 0;
    out = fopen(target, "wb");
    if (!out) { fclose(in); return 0; }
    while ((count = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (fwrite(buffer, 1, count, out) != count) { fclose(in); fclose(out); return 0; }
    }
    fclose(in);
    return fclose(out) == 0;
}

static void pause_ms(unsigned milliseconds) {
#ifdef _WIN32
    Sleep(milliseconds);
#else
    usleep(milliseconds * 1000U);
#endif
}

static const char *arg_after(int argc, char **argv, const char *needle) {
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], needle) == 0) return argv[i + 1];
    }
    return NULL;
}

static void log_launch(int argc, char **argv) {
    const char *path = getenv("FAKE_DOUBAO_LAUNCH_LOG");
    if (!path || !path[0]) return;
    FILE *f = fopen(path, "ab");
    if (!f) return;
    for (int i = 0; i < argc; i++) fprintf(f, "%s%s", i ? "|" : "", argv[i]);
    if (getenv("FAKE_DOUBAO_LOG_ENV")) {
        const char *local = getenv("LOCALAPPDATA");
        fprintf(f, "|env:LOCALAPPDATA=%s", local ? local : "");
    }
    fputc('\n', f);
    fclose(f);
}

static void request_id(const char *line, char *out, size_t cap) {
    const char *p = strstr(line, "\"id\":");
    if (!p) { snprintf(out, cap, "null"); return; }
    p += 5;
    while (*p == ' ' || *p == '\t') p++;
    size_t i = 0;
    if (*p == '"') {
        out[i++] = *p++;
        while (*p && i + 2 < cap) {
            out[i++] = *p;
            if (*p++ == '"') break;
        }
    } else {
        while (*p && strchr("0123456789-", *p) && i + 1 < cap) out[i++] = *p++;
    }
    out[i] = 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    log_launch(argc, argv);

    if (argc >= 3 && strcmp(argv[1], "auth") == 0 && strcmp(argv[2], "status") == 0) {
        char auth[4096] = "";
        auth_path(auth, sizeof(auth));
        if (file_exists(auth)) {
            char user[128] = "";
            auth_user(user, sizeof(user), auth);
            printf("Logged in; account verified\nUser ID: %s\n", user);
            return 0;
        }
        fprintf(stderr, "Not logged in\n");
        return 1;
    }
    if (argc >= 3 && strcmp(argv[1], "model") == 0 && strcmp(argv[2], "list") == 0) {
        printf("{\"models\":[{\"id\":\"model-1\"}]}\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "logout") == 0) {
        char auth[4096] = "";
        if (auth_path(auth, sizeof(auth))) remove(auth);
        printf("Logged out\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "login") == 0) {
        const char *source = getenv("FAKE_QR_SOURCE");
        const char *target = getenv("FAKE_QR_PATH");
        const char *mode = getenv("FAKE_LOGIN_MODE");
        char auth[4096] = "";
        int hasAuth = auth_path(auth, sizeof(auth));
        if (!source || !target || !copy_file(source, target)) {
            fprintf(stderr, "QR generation failed\n");
            return 2;
        }
        printf("QR code: %s\n", target);
        fflush(stdout);
        if (mode && strcmp(mode, "wait") == 0) {
            for (;;) pause_ms(100);
        }
        pause_ms(750);
        if (mode && strcmp(mode, "expired") == 0) {
            fprintf(stderr, "QR code expired\n");
            return 3;
        }
        if (mode && strcmp(mode, "fail") == 0) {
            fprintf(stderr, "Login failed\n");
            return 4;
        }
        if (hasAuth) {
            if (!ensure_auth_parent(auth)) return 5;
            FILE *f = fopen(auth, "wb");
            if (!f) return 5;
            if (getenv("FAKE_PROFILE_AUTH")) {
                const char *user = getenv("FAKE_AUTH_USER_ID");
                fputs(user && user[0] ? user : "42", f);
            } else {
                fputs("fake", f);
            }
            fclose(f);
        }
        printf("Login successful\n");
        return 0;
    }

    const char *model = arg_after(argc, argv, "--model");
    const char *reject = getenv("FAKE_DOUBAO_REJECT_MODEL");
    if (model && reject && strcmp(model, reject) == 0) {
        fprintf(stderr, "--model 参数非法：不支持此模型。\n");
        return 2;
    }

    char line[65536];
    while (fgets(line, sizeof(line), stdin)) {
        char id[80];
        request_id(line, id, sizeof(id));
        if (strstr(line, "\"method\":\"initialize\"")) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":1,\"agentCapabilities\":{\"loadSession\":true},\"authMethods\":[]}}\n", id);
        } else if (strstr(line, "\"method\":\"session/new\"")) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"sessionId\":\"fake-session\",\"modes\":{\"currentModeId\":\"default\",\"availableModes\":[]},\"configOptions\":[],\"models\":{\"currentModelId\":\"model-1\",\"availableModels\":[{\"modelId\":\"model-1\",\"name\":\"Fake\"}]}}}\n", id);
        } else if (strstr(line, "\"method\":\"session/prompt\"")) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"stopReason\":\"end_turn\"}}\n", id);
        } else if (strstr(line, "\"method\":\"session/set_mode\"")) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n", id);
        } else if (strstr(line, "\"method\":\"session/delete\"")) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32601,\"message\":\"not found\"}}\n", id);
        } else {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n", id);
        }
    }
    return 0;
}
