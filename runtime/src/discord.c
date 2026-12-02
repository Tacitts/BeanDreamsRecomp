/* Discord "Now playing" status through the Discord desktop app's local IPC channel
 * (\\.\pipe\discord-ipc-N on Windows, a discord-ipc-N socket in the runtime folder elsewhere). Only used
 * when a Discord application ID is set in Options; nothing is sent anywhere else. Runs on a background
 * thread so a missing or slow Discord never stalls the game. */
#include "rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <SDL3/SDL.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

static char client_id[32];
static SDL_Mutex *lock;
static SDL_Semaphore *wake;
static SDL_AtomicInt running, have_pending;
static char pending_details[128], pending_state[128];
static int64_t start_time;

/* ------------------------------------------------------------ transport */

#ifdef _WIN32
static HANDLE pipe = INVALID_HANDLE_VALUE;
static int ipc_open(int i) {
    char name[64];
    snprintf(name, sizeof name, "\\\\.\\pipe\\discord-ipc-%d", i);
    pipe = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    return pipe != INVALID_HANDLE_VALUE;
}
static int ipc_is_open(void) { return pipe != INVALID_HANDLE_VALUE; }
static void ipc_close(void) { if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe); pipe = INVALID_HANDLE_VALUE; }
static int ipc_write(const void *p, uint32_t n) { DWORD w; return WriteFile(pipe, p, n, &w, NULL) && w == n; }
static int ipc_read(void *p, uint32_t n) { DWORD r; return ReadFile(pipe, p, n, &r, NULL) ? (int)r : 0; }
static unsigned long pid(void) { return GetCurrentProcessId(); }
#else
static int sock = -1;
static int ipc_open(int i) {
    const char *dirs[] = {SDL_getenv("XDG_RUNTIME_DIR"), SDL_getenv("TMPDIR"), SDL_getenv("TMP"), SDL_getenv("TEMP"), "/tmp"};
    for (unsigned d = 0; d < sizeof dirs / sizeof *dirs; d++) {
        if (!dirs[d]) continue;
        struct sockaddr_un a = {.sun_family = AF_UNIX};
        snprintf(a.sun_path, sizeof a.sun_path, "%s/discord-ipc-%d", dirs[d], i);
        sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) return 0;
        if (connect(sock, (struct sockaddr *)&a, sizeof a) == 0) return 1;
        close(sock);
        sock = -1;
    }
    return 0;
}
static int ipc_is_open(void) { return sock >= 0; }
static void ipc_close(void) { if (sock >= 0) close(sock); sock = -1; }
static int ipc_write(const void *p, uint32_t n) { return write(sock, p, n) == (ssize_t)n; }
static int ipc_read(void *p, uint32_t n) { ssize_t r = read(sock, p, n); return r > 0 ? (int)r : 0; }
static unsigned long pid(void) { return (unsigned long)getpid(); }
#endif

static int send_frame(int op, const char *json) {
    uint32_t hdr[2] = {(uint32_t)op, (uint32_t)strlen(json)};
    if (!ipc_write(hdr, 8) || !ipc_write(json, hdr[1])) return 0;
    /* read and discard the reply */
    uint32_t rh[2];
    if (ipc_read(rh, 8) != 8) return 0;
    char *buf = malloc(rh[1] + 1u);
    uint32_t got = 0;
    int n;
    while (got < rh[1] && (n = ipc_read(buf + got, rh[1] - got)) > 0) got += (uint32_t)n;
    free(buf);
    return 1;
}

static int connect_ipc(void) {
    for (int i = 0; i < 10; i++) {
        if (!ipc_open(i)) continue;
        char hello[128];
        snprintf(hello, sizeof hello, "{\"v\":1,\"client_id\":\"%s\"}", client_id);
        if (send_frame(0, hello)) return 1;
        ipc_close();
    }
    return 0;
}

/* ------------------------------------------------------------ presence */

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

static int SDLCALL discord_thread(void *p) {
    (void)p;
    int nonce = 1;
    while (SDL_GetAtomicInt(&running)) {
        SDL_WaitSemaphoreTimeout(wake, 15000);
        if (!SDL_GetAtomicInt(&running)) break;
        if (!SDL_SetAtomicInt(&have_pending, 0)) continue;
        if (!ipc_is_open() && !connect_ipc()) continue;   /* Discord not running: try later */
        char d[160], s[160], msg[768];
        SDL_LockMutex(lock);
        json_escape(pending_details, d, sizeof d);
        json_escape(pending_state, s, sizeof s);
        SDL_UnlockMutex(lock);
        snprintf(msg, sizeof msg,
                 "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu,\"activity\":{\"details\":\"%s\",\"state\":\"%s\","
                 "\"timestamps\":{\"start\":%lld}}},\"nonce\":\"%d\"}",
                 pid(), d, s, (long long)start_time, nonce++);
        if (!send_frame(1, msg)) { ipc_close(); SDL_SetAtomicInt(&have_pending, 1); }
        SDL_Delay(4000);   /* Discord rate-limits presence updates */
    }
    return 0;
}

void rt_discord_init(const char *id) {
    for (const char *p = id; *p; p++) if (*p < '0' || *p > '9') { rt_log("discord: application ID must be digits"); return; }
    snprintf(client_id, sizeof client_id, "%s", id);
    lock = SDL_CreateMutex();
    wake = SDL_CreateSemaphore(0);
    start_time = (int64_t)time(NULL);
    SDL_SetAtomicInt(&running, 1);
    SDL_DetachThread(SDL_CreateThread(discord_thread, "discord", NULL));
    rt_discord_update("Playing Bean Dreams", "Starting up");
}

void rt_discord_update(const char *details, const char *state) {
    if (!SDL_GetAtomicInt(&running)) return;
    SDL_LockMutex(lock);
    snprintf(pending_details, sizeof pending_details, "%s", details);
    snprintf(pending_state, sizeof pending_state, "%s", state && *state ? state : " ");
    SDL_UnlockMutex(lock);
    SDL_SetAtomicInt(&have_pending, 1);
    SDL_SignalSemaphore(wake);
}

void rt_discord_shutdown(void) {
    if (!SDL_GetAtomicInt(&running)) return;
    SDL_SetAtomicInt(&running, 0);
    SDL_SignalSemaphore(wake);
    ipc_close();
}
