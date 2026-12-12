/* The Windows app's POSIX pieces (wwin1; run/win/hulk_win_compat.h, docs/wasm-port.md "The Windows app"). Paths are
 * UTF-8 (the manifest's active code page; converted to UTF-16 for the wide APIs here). Built only for x86-64 Windows
 * (tools/wasm_windows.py), never for the module. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>

#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>

static wchar_t* widen(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static char* narrow(const wchar_t* w, char* out, size_t cap) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
    if (n <= 0) return NULL;
    return out;
}

char* hulk_win_slashes(char* p) {
    for (char* c = p; c && *c; c++)
        if (*c == '\\') *c = '/';
    return p;
}

/* Every file the app opens is binary (the module's saves, the disc, packs): the CRT's text mode would turn bytes
 * 0x0a / 0x1a into other things. stdout / stderr too, so logs and the replay's records carry plain '\n'. */
/* A bad descriptor or argument to a CRT call (a write to the missing stdout of a program started from Explorer)
 * returns an error, as on POSIX, instead of the UCRT's default of ending the process. */
static void hulk_win_invalid_parameter(const wchar_t* e, const wchar_t* f, const wchar_t* file, unsigned line,
                                       uintptr_t r) {
    (void)e, (void)f, (void)file, (void)line, (void)r;
}
__attribute__((constructor)) static void hulk_win_binary(void) {
    _set_invalid_parameter_handler(hulk_win_invalid_parameter);
    _set_fmode(_O_BINARY);
    if (_fileno(stdout) >= 0) _setmode(_fileno(stdout), _O_BINARY);
    if (_fileno(stderr) >= 0) _setmode(_fileno(stderr), _O_BINARY);
    /* the pacer (interp.cpp waitUntil) sleeps to 1 ms before its deadline and yields the rest: Windows' default 15.6 ms
     * timer would make every sleep a whole tick (a 120 Hz present every 2nd tick). 1 ms for the process's life */
    timeBeginPeriod(1);
}

int hulk_win_stdio_redirected(void) {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    return h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN && _fileno(stderr) >= 0;
}

void hulk_win_stdio_to(const char* path) {
    FILE* f = fopen(path, "w");
    if (f) fclose(f);
    if (!freopen(path, "a", stdout) || !freopen(path, "a", stderr)) return;
    /* (the module's lines go out through write(1 / 2): run/native.c fd_write) */
    if (_fileno(stdout) != 1) _dup2(_fileno(stdout), 1);
    if (_fileno(stderr) != 2) _dup2(_fileno(stderr), 2);
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
}

static ssize_t positional(int fd, void* buf, size_t n, off_t off, int write) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    if (n > 0x7fffffff) n = 0x7fffffff;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)((uint64_t)off & 0xffffffffu);
    ov.OffsetHigh = (DWORD)((uint64_t)off >> 32);
    DWORD done = 0;
    BOOL ok = write ? WriteFile(h, buf, (DWORD)n, &done, &ov) : ReadFile(h, buf, (DWORD)n, &done, &ov);
    if (!ok) {
        DWORD e = GetLastError();
        if (!write && e == ERROR_HANDLE_EOF) return 0;
        errno = EIO;
        return -1;
    }
    return (ssize_t)done;
}
ssize_t pread(int fd, void* buf, size_t n, off_t off) { return positional(fd, buf, n, off, 0); }
ssize_t pwrite(int fd, const void* buf, size_t n, off_t off) { return positional(fd, (void*)buf, n, off, 1); }

int setenv(const char* name, const char* value, int overwrite) {
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    if (!overwrite && getenv(name)) return 0;
    /* (an empty value: _putenv_s would remove the variable; POSIX keeps it set and empty. The app never sets one empty) */
    return _putenv_s(name, value ? value : "") ? -1 : 0;
}
int unsetenv(const char* name) { return _putenv_s(name, "") ? -1 : 0; }

char* realpath(const char* path, char* resolved) {
    wchar_t* w = widen(path);
    if (!w) return NULL;
    wchar_t full[4096];
    DWORD n = GetFullPathNameW(w, 4096, full, NULL);
    free(w);
    if (!n || n >= 4096 || GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) {
        errno = ENOENT;
        return NULL;
    }
    char tmp[4096 * 3];
    if (!narrow(full, tmp, sizeof tmp)) return NULL;
    hulk_win_slashes(tmp);
    size_t len = strlen(tmp);
    while (len > 3 && tmp[len - 1] == '/') tmp[--len] = 0;      /* (keep "C:/") */
    if (!resolved) return _strdup(tmp);
    if (len >= 4096) {          /* (the callers' buffers are PATH_MAX, 4096 in hulk_win_compat.h) */
        errno = ENAMETOOLONG;
        return NULL;
    }
    memcpy(resolved, tmp, len + 1);
    return resolved;
}

int hulk_win_mkdir(const char* path) {
    wchar_t* w = widen(path);
    if (!w) return -1;
    BOOL ok = CreateDirectoryW(w, NULL);
    DWORD e = ok ? 0 : GetLastError();
    free(w);
    if (ok) return 0;
    errno = e == ERROR_ALREADY_EXISTS ? EEXIST : e == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
    return -1;
}

int hulk_win_rename(const char* from, const char* to) {
    wchar_t *a = widen(from), *b = widen(to);
    BOOL ok = a && b && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
    free(a), free(b);
    if (ok) return 0;
    errno = EACCES;
    return -1;
}

int utimes(const char* path, const struct timeval* tv) {
    (void)tv;   /* (the one caller marks a file recently used: now) */
    wchar_t* w = widen(path);
    if (!w) return -1;
    HANDLE h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return -1;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    BOOL ok = SetFileTime(h, NULL, &ft, &ft);
    CloseHandle(h);
    return ok ? 0 : -1;
}

const char* hulk_win_tmpdir(void) {
    static char dir[1024];
    if (dir[0]) return dir;
    wchar_t w[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, w);
    if (!n || !narrow(w, dir, sizeof dir)) snprintf(dir, sizeof dir, "C:/Windows/Temp");
    hulk_win_slashes(dir);
    size_t len = strlen(dir);
    if (len > 3 && dir[len - 1] == '/') dir[len - 1] = 0;
    return dir;
}

const char* hulk_win_exe_path(void) {
    static char path[4096];
    if (path[0]) return path;
    wchar_t w[4096];
    DWORD n = GetModuleFileNameW(NULL, w, 4096);
    if (!n || n >= 4096 || !narrow(w, path, sizeof path)) return path;
    return hulk_win_slashes(path);
}

const char* hulk_win_exe_dir(void) {
    static char dir[4096];
    if (dir[0]) return dir;
    snprintf(dir, sizeof dir, "%s", hulk_win_exe_path());
    char* slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    return dir;
}

/* ------------------------------------------------------------------------------------------- dlfcn */
static char s_dlerr[512];
static int s_dlerr_set;

static void dl_fail(const char* what, const char* name) {
    DWORD e = GetLastError();
    snprintf(s_dlerr, sizeof s_dlerr, "%s %s: error %lu", what, name ? name : "(null)", (unsigned long)e);
    s_dlerr_set = 1;
}

void* dlopen(const char* path, int mode) {
    (void)mode;
    if (!path) return (void*)GetModuleHandleW(NULL);
    wchar_t* w = widen(path);
    if (!w) return NULL;
    /* a path with a folder: its own folder's DLLs first (FFmpeg's libraries load each other); a bare name: the
       standard order (the executable's folder, then the system's) */
    int has_dir = strchr(path, '/') || strchr(path, '\\');
    for (wchar_t* c = w; *c; c++)
        if (*c == L'/') *c = L'\\';
    HMODULE h = LoadLibraryExW(w, NULL, has_dir ? LOAD_WITH_ALTERED_SEARCH_PATH : 0);
    free(w);
    if (!h) dl_fail("cannot load", path);
    return (void*)h;
}

void* dlsym(void* handle, const char* name) {
    HMODULE h = handle ? (HMODULE)handle : GetModuleHandleW(NULL);
    void* p = (void*)GetProcAddress(h, name);
    if (!p) dl_fail("no symbol", name);
    return p;
}

int dlclose(void* handle) { return handle && FreeLibrary((HMODULE)handle) ? 0 : -1; }

char* dlerror(void) {
    if (!s_dlerr_set) return NULL;
    s_dlerr_set = 0;
    return s_dlerr;
}

#endif /* _WIN32 */
