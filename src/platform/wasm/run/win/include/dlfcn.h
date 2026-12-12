/* <dlfcn.h> for the Windows app (wwin1): LoadLibrary / GetProcAddress behind the POSIX names (run/win/compat.c). A
 * path is UTF-8; a bare name is searched for the Windows way (the executable's folder first, then the system's). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#define RTLD_LAZY 1
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#define RTLD_GLOBAL 0x100
#define RTLD_DEFAULT ((void*)0)
void* dlopen(const char* path, int mode);
void* dlsym(void* handle, const char* name);
int dlclose(void* handle);
char* dlerror(void);
#ifdef __cplusplus
}
#endif
