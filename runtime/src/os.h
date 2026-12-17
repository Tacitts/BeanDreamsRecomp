/* The runtime's portable layer: paths, files and folders, processes and small system services.
 * Paths are UTF-8 everywhere. Almost everything is implemented on SDL3 (os.c); the few things SDL
 * doesn't cover live in os_win.c (and, later, os_posix.c). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
#define OS_SEP "\\"
#else
#define OS_SEP "/"
#endif
#define OS_PATH 1024

/* where things live: the folder of the executable, and its game\ folder */
void os_paths_init(void);
const char *os_exe_dir(void);
/* the player's files: settings, screenshots and game/. The program's folder, except on macOS
 * (~/Library/Application Support/BeanDreamsRecomp, since an .app bundle is read-only). */
const char *os_data_dir(void);
const char *os_game_dir(void);   /* os_data_dir()/game */
const char *os_exe_path(void);                      /* the running executable */

/* out = a + SEP + b (+ SEP + c ...); the list ends with NULL */
char *os_join(char *out, size_t cap, const char *a, ...);

FILE *os_fopen(const char *path, const char *mode);
int os_exists(const char *path);
int os_is_dir(const char *path);
int os_mkdir(const char *path);                     /* creates parents too */
int os_remove(const char *path);                    /* a file or an empty folder */
void os_remove_tree(const char *path);
int os_rename(const char *from, const char *to);    /* replaces `to` */
int os_copy_file(const char *from, const char *to);
int64_t os_file_size(const char *path);             /* -1 if missing */
int64_t os_file_mtime(const char *path);            /* nanoseconds; 0 if missing */
char *os_read_file(const char *path, size_t *len);  /* malloc'd, NUL-terminated; NULL if missing */
int os_write_file(const char *path, const void *data, size_t len);

/* names in a folder (not "." or ".."); return non-zero from the callback to stop */
typedef int (*os_dir_fn)(void *ctx, const char *name, int is_dir);
int os_list_dir(const char *dir, os_dir_fn fn, void *ctx);

/* Run a program and wait. Each line of its output (stdout + stderr) goes to `line` if given.
 * Returns the exit code, or -1 if it couldn't start. `cancel` (optional) is polled: when it becomes
 * non-zero the process is killed. */
int os_run(const char *const *argv, const char *cwd, void (*line)(void *ctx, const char *text), void *ctx,
           volatile long *cancel);
/* start a program without waiting (e.g. the launcher restarting itself) */
int os_spawn(const char *const *argv, const char *cwd);

void os_open_folder(const char *path);              /* in the file manager */
void os_open_file(const char *path);                /* with its default program */

/* zeroed, page-aligned, read/write memory (the game image, guest stacks); never freed */
void *os_alloc_pages(size_t size);

/* local time as "YYYY-MM-DD HH.MM.SS" (save backup names) or other formats */
void os_local_time(int *y, int *mo, int *d, int *h, int *mi, int *s, int *ms);

/* dark window title bar and black window outline where the system draws them (Windows); no-op elsewhere */
struct SDL_Window;
void os_window_dark_titlebar(struct SDL_Window *w);

#ifdef __cplusplus
}
#endif
