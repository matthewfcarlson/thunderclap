/* The Windows app's POSIX pieces (wwin1; docs/wasm-port.md "The Windows app"): force-included (-include) into every
 * runner unit of the x86-64 Windows build (tools/wasm_windows.py, llvm-mingw's clang and its UCRT / winpthreads), never
 * into the module's C. What mingw-w64 lacks or spells differently is declared here and implemented in run/win/compat.c
 * on Win32 (wide-character file APIs: paths are UTF-8, as the manifest's active code page makes the CRT's). Nothing here
 * includes <windows.h>: its macros (min, max, near, ERROR...) stay out of the runner's code. */
#pragma once
#ifdef _WIN32

#ifndef _POSIX_THREAD_SAFE_FUNCTIONS
#define _POSIX_THREAD_SAFE_FUNCTIONS 200112L      /* localtime_r / gmtime_r from mingw's <time.h> */
#endif
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif
/* (positional reads and writes: ReadFile / WriteFile with an OVERLAPPED offset on the descriptor's handle) */
ssize_t pread(int fd, void* buf, size_t n, off_t off);
ssize_t pwrite(int fd, const void* buf, size_t n, off_t off);
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);
char* realpath(const char* path, char* resolved);       /* GetFullPathNameW; '/' separators; null when missing */
int hulk_win_mkdir(const char* path);
int hulk_win_rename(const char* from, const char* to); /* replaces an existing file, as POSIX rename does */
int utimes(const char* path, const struct timeval* tv);
/* the folder for scratch files (%TEMP%, '/' separators) */
const char* hulk_win_tmpdir(void);
/* the executable's folder ('/' separators, no trailing '/') */
const char* hulk_win_exe_dir(void);
/* the executable's own path ('/' separators) */
const char* hulk_win_exe_path(void);
/* stdout and stderr lead somewhere (a console, a pipe or a file the caller gave) */
int hulk_win_stdio_redirected(void);
/* stdout and stderr (the streams and descriptors 1 and 2) appended to PATH, made empty first */
void hulk_win_stdio_to(const char* path);
/* '\\' -> '/' in place; returns p */
char* hulk_win_slashes(char* p);
#ifdef __cplusplus
}
#endif

/* (mingw's PATH_MAX is 260; the callers size realpath's buffer by it: run/win/compat.c fills up to 4096) */
#undef PATH_MAX
#define PATH_MAX 4096
#define mkdir(path, mode) hulk_win_mkdir(path)
#define rename(from, to) hulk_win_rename(from, to)
#define lstat stat                  /* (no symbolic links in the app's own folders) */
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) 0
#endif

#endif /* _WIN32 */
