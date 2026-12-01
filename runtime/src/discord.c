/* Discord "Now playing" status through the Discord desktop app's local IPC pipe
 * (\\.\pipe\discord-ipc-N). Only used when a Discord application ID is set in Options; nothing is
 * sent anywhere else. Runs on a background thread so a missing or slow Discord never stalls the game. */
#include "rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <time.h>

static HANDLE pipe = INVALID_HANDLE_VALUE;
static char client_id[32];
static CRITICAL_SECTION lock;
static HANDLE wake;
static volatile LONG running;
static char pending_details[128], pending_state[128];
static volatile LONG have_pending;
static int64_t start_time;

static int send_frame(int op, const char *json) {
    uint32_t hdr[2] = {(uint32_t)op, (uint32_t)strlen(json)};
    DWORD n;
    if (!WriteFile(pipe, hdr, 8, &n, NULL) || !WriteFile(pipe, json, hdr[1], &n, NULL)) return 0;
    /* read and discard the reply */
    uint32_t rh[2];
    if (!ReadFile(pipe, rh, 8, &n, NULL) || n != 8) return 0;
    char *buf = malloc(rh[1] + 1u);
    DWORD got = 0;
    while (got < rh[1] && ReadFile(pipe, buf + got, rh[1] - got, &n, NULL) && n) got += n;
    free(buf);
    return 1;
}

static int connect_pipe(void) {
    for (int i = 0; i < 10; i++) {
        char name[64];
        snprintf(name, sizeof name, "\\\\.\\pipe\\discord-ipc-%d", i);
        pipe = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (pipe != INVALID_HANDLE_VALUE) {
            char hello[128];
            snprintf(hello, sizeof hello, "{\"v\":1,\"client_id\":\"%s\"}", client_id);
            if (send_frame(0, hello)) return 1;
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
    }
    return 0;
}

static void json_escape(const char *in, char *out, size_t cap) {
    size_t n = 0;
    for (; *in && n + 7 < cap; in++) {
        unsigned char ch = (unsigned char)*in;
        if (ch == '"' || ch == '\\') { out[n++] = '\\'; out[n++] = (char)ch; }
        else if (ch < 32) n += (size_t)snprintf(out + n, cap - n, "\\u%04x", ch);
        else out[n++] = (char)ch;
    }
    out[n] = 0;
}

static DWORD WINAPI discord_thread(LPVOID p) {
    (void)p;
    int nonce = 1;
    while (running) {
        WaitForSingleObject(wake, 15000);
        if (!running) break;
        if (!InterlockedExchange(&have_pending, 0)) continue;
        if (pipe == INVALID_HANDLE_VALUE && !connect_pipe()) continue;   /* Discord not running: try later */
        char d[160], s[160], msg[768];
        EnterCriticalSection(&lock);
        json_escape(pending_details, d, sizeof d);
        json_escape(pending_state, s, sizeof s);
        LeaveCriticalSection(&lock);
        snprintf(msg, sizeof msg,
                 "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu,\"activity\":{\"details\":\"%s\",\"state\":\"%s\","
                 "\"timestamps\":{\"start\":%lld}}},\"nonce\":\"%d\"}",
                 GetCurrentProcessId(), d, s, (long long)start_time, nonce++);
        if (!send_frame(1, msg)) { CloseHandle(pipe); pipe = INVALID_HANDLE_VALUE; InterlockedExchange(&have_pending, 1); }
        Sleep(4000);   /* Discord rate-limits presence updates */
    }
    return 0;
}

void rt_discord_init(const char *id) {
    for (const char *p = id; *p; p++) if (*p < '0' || *p > '9') { rt_log("discord: application ID must be digits"); return; }
    snprintf(client_id, sizeof client_id, "%s", id);
    InitializeCriticalSection(&lock);
    wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    start_time = (int64_t)time(NULL);
    running = 1;
    CloseHandle(CreateThread(NULL, 0, discord_thread, NULL, 0, NULL));
    rt_discord_update("Playing Bean Dreams", "Starting up");
}

void rt_discord_update(const char *details, const char *state) {
    if (!running) return;
    EnterCriticalSection(&lock);
    snprintf(pending_details, sizeof pending_details, "%s", details);
    snprintf(pending_state, sizeof pending_state, "%s", state && *state ? state : " ");
    LeaveCriticalSection(&lock);
    InterlockedExchange(&have_pending, 1);
    SetEvent(wake);
}

void rt_discord_shutdown(void) {
    if (!running) return;
    running = 0;
    SetEvent(wake);
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
}
