#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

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

static int read_text_file(const char *path, char *out, size_t cap) {
    if (!path || !path[0] || cap == 0) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t count = fread(out, 1, cap - 1, f);
    fclose(f);
    out[count] = 0;
    while (count && (out[count - 1] == '\r' || out[count - 1] == '\n')) out[--count] = 0;
    return count > 0;
}

static int write_text_file(const char *path, const char *text) {
    if (!path || !path[0]) return 0;
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fputs(text ? text : "", f) >= 0;
    return fclose(f) == 0 && ok;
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

static int json_string_field(const char *line, const char *key, char *out, size_t cap) {
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(line, needle);
    if (!p) return 0;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && p[1]) { out[i++] = p[1]; p += 2; }
        else out[i++] = *p++;
    }
    out[i] = 0;
    return *p == '"';
}

static void log_launch(int argc, char **argv) {
    const char *path = getenv("FAKE_DOUBAO_LAUNCH_LOG");
    if (!path || !path[0]) return;
    FILE *f = fopen(path, "ab");
    if (!f) return;
    for (int i = 0; i < argc; i++) fprintf(f, "%s%s", i ? "|" : "", argv[i]);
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
        const char *auth = getenv("FAKE_AUTH_FILE");
        const char *user = getenv("FAKE_AUTH_USER_ID");
        char user_file_value[128];
        if (read_text_file(getenv("FAKE_AUTH_USER_FILE"), user_file_value, sizeof(user_file_value))) user = user_file_value;
        if (!user || !user[0]) user = "42";
        const char *authOutFile = getenv("FAKE_AUTH_STDOUT_FILE");
        if (authOutFile && authOutFile[0]) {
            char outBuf[1024];
            if (read_text_file(authOutFile, outBuf, sizeof(outBuf))) {
                fwrite(outBuf, 1, strlen(outBuf), stdout);
            }
            fputc('\n', stdout);
            fflush(stdout);
            const char *outOk = getenv("FAKE_AUTH_STDOUT_OK");
            return (outOk && strcmp(outOk, "1") == 0) ? 0 : 1;
        }
        const char *mode = getenv("FAKE_AUTH_STATUS_MODE");
        if (mode && strcmp(mode, "unknown") == 0) {
            fprintf(stderr, "Verification timeout\n");
            return 2;
        }
        const char *staleCounter = getenv("FAKE_AUTH_STALE_COUNTER");
        if (!file_exists(auth) && staleCounter && file_exists(staleCounter)) {
            char buf[32] = "0";
            int remaining = 0;
            if (read_text_file(staleCounter, buf, sizeof(buf))) remaining = atoi(buf);
            if (remaining > 0) {
                char next[32];
                snprintf(next, sizeof(next), "%d", remaining - 1);
                write_text_file(staleCounter, next);
                printf("Logged in; account verified\nUser ID: %s\n", user);
                return 0;
            }
        }
        if (file_exists(auth)) {
            printf("Logged in; account verified\n");
            if (!mode || strcmp(mode, "no-user-id") != 0) printf("User ID: %s\n", user);
            return 0;
        }
        fprintf(stderr, "Not logged in\n");
        return 1;
    }
    if (argc >= 3 && strcmp(argv[1], "model") == 0 && strcmp(argv[2], "list") == 0) {
        const char *delay = getenv("FAKE_MODEL_DELAY_MS");
        const char *model_file = getenv("FAKE_MODEL_FILE");
        char model_json[65536];
        if (delay && delay[0]) pause_ms((unsigned)strtoul(delay, NULL, 10));
        if (getenv("FAKE_MODEL_FAIL") && strcmp(getenv("FAKE_MODEL_FAIL"), "1") == 0) {
            fprintf(stderr, "Model list failed\n");
            return 7;
        }
        if (read_text_file(model_file, model_json, sizeof(model_json))) printf("%s\n", model_json);
        else printf("{\"models\":[{\"id\":\"model-1\",\"name\":\"Fake\",\"is_default\":true}]}\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "logout") == 0) {
        const char *auth = getenv("FAKE_AUTH_FILE");
        if (getenv("FAKE_LOGOUT_FAIL") && strcmp(getenv("FAKE_LOGOUT_FAIL"), "1") == 0) {
            fprintf(stderr, "Logout failed\n");
            return 8;
        }
        const char *staleCounter = getenv("FAKE_AUTH_STALE_COUNTER");
        const char *staleCount = getenv("FAKE_AUTH_STALE_COUNT");
        if (staleCounter && staleCounter[0] && staleCount && staleCount[0]) write_text_file(staleCounter, staleCount);
        const char *lcFile = getenv("FAKE_LOGOUT_COUNT_FILE");
        if (lcFile && lcFile[0]) {
            char prev[64] = "0";
            int n = read_text_file(lcFile, prev, sizeof(prev)) ? atoi(prev) : 0;
            char buf[32];
            snprintf(buf, sizeof(buf), "%d", n + 1);
            write_text_file(lcFile, buf);
        }
        if (auth && auth[0]) remove(auth);
        printf("Logged out\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "login") == 0) {
        const char *scenario = getenv("FAKE_LOGIN_SCENARIO");
        const char *scFile = getenv("FAKE_LOGIN_SCENARIO_FILE");
        int scAttempt = 1;
        if (scFile && scFile[0]) {
            char prev[64] = "0";
            int n = read_text_file(scFile, prev, sizeof(prev)) ? atoi(prev) : 0;
            scAttempt = n + 1;
            char buf[32];
            snprintf(buf, sizeof(buf), "%d", scAttempt);
            write_text_file(scFile, buf);
        }
        if (scenario && strcmp(scenario, "real_lock") == 0) {
            int need = getenv("FAKE_LOGIN_SCENARIO_COUNT") ? atoi(getenv("FAKE_LOGIN_SCENARIO_COUNT")) : 3;
            if (scAttempt <= need) {
                fprintf(stderr, "\347\231\273\345\275\225\344\274\232\350\257\235\346\255\243\350\242\253\345\205\266\344\273\226 CLI \350\277\233\347\250\213\344\275\277\347\224\250\n");
                fprintf(stderr, "\350\257\267\347\255\211\345\276\205\350\257\245\350\277\233\347\250\213\351\200\200\345\207\272\357\274\214\346\210\226\345\234\250\345\205\266\347\273\210\347\253\257\346\214\211 Ctrl+C \345\220\216\351\207\215\350\257\225\n");
                fflush(stderr);
                return 1; /* real CLI exits non-zero (not 7) on session lock */
            }
        } else if (scenario && strcmp(scenario, "qr_expire_once") == 0 && scAttempt == 1) {
            const char *outPng = getenv("FAKE_QR_PATH");
            if (!outPng || !copy_file(getenv("FAKE_QR_SOURCE"), outPng)) {
                fprintf(stderr, "cannot write QR png\n");
                return 2;
            }
            const char *qfmt = getenv("FAKE_QR_FORMAT");
            if (qfmt && strcmp(qfmt, "qr_image") == 0) {
                printf("QR_IMAGE=%s\n", outPng);
            } else {
                printf("QR code: %s\n", outPng);
            }
            fflush(stdout);
            pause_ms(500);
            printf("\347\231\273\345\275\225\344\272\214\347\273\264\347\240\201\345\267\262\350\277\207\346\234\237\357\274\214\350\257\267\350\277\220\350\241\214 doubao login \350\216\267\345\217\226\346\226\260\344\272\214\347\273\264\347\240\201\n");
            fflush(stdout);
            return 2; /* non-zero after QR shown: must auto-refresh */
        }
        const char *source = getenv("FAKE_QR_SOURCE");
        const char *target = getenv("FAKE_QR_PATH");
        const char *mode = getenv("FAKE_LOGIN_MODE");
        const char *auth = getenv("FAKE_AUTH_FILE");
        const char *transientFile = getenv("FAKE_LOGIN_TRANSIENT_FILE");
        if (transientFile && transientFile[0]) {
            char buf[32] = "0";
            int remaining = 0;
            if (read_text_file(transientFile, buf, sizeof(buf))) {
                remaining = atoi(buf);
            } else {
                const char *initial = getenv("FAKE_LOGIN_TRANSIENT_COUNT");
                remaining = initial ? atoi(initial) : 0;
            }
            if (remaining > 0) {
                char next[32];
                snprintf(next, sizeof(next), "%d", remaining - 1);
                write_text_file(transientFile, next);
                fprintf(stderr, "conflict: \346\255\243\345\234\250\345\210\207\346\215\242\350\264\246\345\217\267\357\274\214\350\257\267\347\250\215\345\220\216\351\207\215\350\257\225\n");
                return 7;
            }
        }
        if (!source || !target) {
            fprintf(stderr, "QR generation failed\n");
            return 2;
        }
        const char *writeDelay = getenv("FAKE_QR_WRITE_DELAY_MS");
        unsigned delayMs = (writeDelay && writeDelay[0]) ? (unsigned)strtoul(writeDelay, NULL, 10) : 0;
        if (delayMs) {
            if (getenv("FAKE_QR_FORMAT") && strcmp(getenv("FAKE_QR_FORMAT"), "qr_image") == 0) printf("QR_IMAGE=%s\n", target);
            else printf("QR code: %s\n", target);
            fflush(stdout);
            pause_ms(delayMs);
        }
        if (!copy_file(source, target)) {
            fprintf(stderr, "QR generation failed\n");
            return 2;
        }
        if (!delayMs) {
            if (getenv("FAKE_QR_FORMAT") && strcmp(getenv("FAKE_QR_FORMAT"), "qr_image") == 0) printf("QR_IMAGE=%s\n", target);
            else printf("QR code: %s\n", target);
            fflush(stdout);
        }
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
        if (auth && auth[0]) {
            FILE *f = fopen(auth, "wb");
            if (!f) return 5;
            fputs("fake", f);
            fclose(f);
        }
        const char *login_user = getenv("FAKE_LOGIN_USER_ID");
        if (login_user && login_user[0] && !write_text_file(getenv("FAKE_AUTH_USER_FILE"), login_user)) return 6;
        printf("Login successful\n");
        return 0;
    }

    const char *model = arg_after(argc, argv, "--model");
    const char *reject = getenv("FAKE_DOUBAO_REJECT_MODEL");
    if (model && reject && strcmp(model, reject) == 0) {
        fprintf(stderr, "--model \345\217\202\346\225\260\351\235\236\346\263\225\357\274\232\344\270\215\346\224\257\346\214\201\346\255\244\346\250\241\345\236\213\343\200\202\n");
        return 2;
    }

    char sessionModel[128] = "model-1";
    char sessionEffort[32] = "low";
    const char *defEff = getenv("FAKE_DEFAULT_EFFORT");
    if (defEff && defEff[0]) snprintf(sessionEffort, sizeof(sessionEffort), "%s", defEff);
    if (model && model[0] && strcmp(model, "-") != 0) snprintf(sessionModel, sizeof(sessionModel), "%s", model);
    const char *acpDefault = getenv("FAKE_ACP_CURRENT_MODEL");
    if (!model && acpDefault && acpDefault[0]) snprintf(sessionModel, sizeof(sessionModel), "%s", acpDefault);

    char line[65536];
    while (fgets(line, sizeof(line), stdin)) {
        const char *stdinLog = getenv("FAKE_DOUBAO_STDIN_LOG");
        if (stdinLog && stdinLog[0]) {
            FILE *lf = fopen(stdinLog, "ab");
            if (lf) { fputs(line, lf); if (!strchr(line, '\n')) fputc('\n', lf); fclose(lf); }
        }
        char id[80];
        request_id(line, id, sizeof(id));
        if (strstr(line, "\"method\":\"initialize\"")) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":1,\"agentCapabilities\":{\"loadSession\":true},\"authMethods\":[]}}\n", id);
        } else if (strstr(line, "\"method\":\"session/new\"")) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"sessionId\":\"fake-session\",\"modes\":{\"currentModeId\":\"default\",\"availableModes\":[]},"
                   "\"configOptions\":[{\"type\":\"select\",\"id\":\"model\",\"name\":\"Model\",\"category\":\"model\",\"currentValue\":\"%s\"},"
                   "{\"type\":\"select\",\"id\":\"effort\",\"name\":\"Effort\",\"category\":\"thought_level\",\"currentValue\":\"%s\","
                   "\"options\":[{\"value\":\"low\",\"name\":\"Low\"},{\"value\":\"medium\",\"name\":\"Medium\"},{\"value\":\"high\",\"name\":\"High\"},{\"value\":\"max\",\"name\":\"Max\"}]}],"
                   "\"models\":{\"currentModelId\":\"%s\",\"availableModels\":[{\"modelId\":\"model-1\",\"name\":\"Fake\"}]}}}\n",
                   id, sessionModel, sessionEffort, sessionModel);
        } else if (strstr(line, "\"method\":\"session/prompt\"")) {
            const char *stateFile = getenv("FAKE_PROMPT_STATE_FILE");
            if (stateFile && stateFile[0]) {
                FILE *sf = fopen(stateFile, "ab");
                if (sf) {
                    fprintf(sf, "{\"model\":\"%s\",\"effort\":\"%s\"}\n", sessionModel, sessionEffort);
                    fclose(sf);
                }
            }
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"stopReason\":\"end_turn\"}}\n", id);
        } else if (strstr(line, "\"method\":\"session/set_config_option\"")) {
            char cfgId[64] = "", val[128] = "";
            json_string_field(line, "configId", cfgId, sizeof(cfgId));
            json_string_field(line, "value", val, sizeof(val));
            if (strcmp(cfgId, "model") == 0) {
                if (reject && val[0] && strcmp(val, reject) == 0) {
                    printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32602,\"message\":\"Unknown model\"}}\n", id);
                } else {
                    if (val[0]) snprintf(sessionModel, sizeof(sessionModel), "%s", val);
                    if (getenv("FAKE_MODEL_EMPTY_RESULT")) {
                        printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n", id);
                    } else {
                        printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"configOptions\":[{\"type\":\"select\",\"id\":\"model\",\"name\":\"Model\",\"category\":\"model\",\"currentValue\":\"%s\"}]}}\n", id, sessionModel);
                    }
                }
            } else if (strcmp(cfgId, "effort") == 0) {
                if (val[0]) snprintf(sessionEffort, sizeof(sessionEffort), "%s", val);
                if (getenv("FAKE_EFFORT_EMPTY_RESULT")) {
                    printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n", id);
                } else {
                    printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"configOptions\":[{\"type\":\"select\",\"id\":\"model\",\"name\":\"Model\",\"category\":\"model\",\"currentValue\":\"%s\"},"
                           "{\"type\":\"select\",\"id\":\"effort\",\"name\":\"Effort\",\"category\":\"thought_level\",\"currentValue\":\"%s\","
                           "\"options\":[{\"value\":\"low\",\"name\":\"Low\"},{\"value\":\"medium\",\"name\":\"Medium\"},{\"value\":\"high\",\"name\":\"High\"},{\"value\":\"max\",\"name\":\"Max\"}]}]}}\n",
                           id, sessionModel, sessionEffort);
                }
            } else {
                printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n", id);
            }
        } else if (strstr(line, "\"method\":\"session/set_model\"")) {
            char mid[128] = "";
            json_string_field(line, "modelId", mid, sizeof(mid));
            if (reject && mid[0] && strcmp(mid, reject) == 0) {
                printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32602,\"message\":\"Unknown model\"}}\n", id);
            } else {
                if (mid[0]) snprintf(sessionModel, sizeof(sessionModel), "%s", mid);
                printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n", id);
            }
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
