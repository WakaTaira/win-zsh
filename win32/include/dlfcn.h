/*
 * dlfcn.h - 動的ライブラリロード (Win32 LoadLibraryW ラッパ)
 */
#ifndef WINZSH_DLFCN_H
#define WINZSH_DLFCN_H

#define RTLD_LAZY   0x0001
#define RTLD_NOW    0x0002
#define RTLD_GLOBAL 0x0100
#define RTLD_LOCAL  0x0000

void *wzsh_dlopen(const char *filename, int flags);
void *wzsh_dlsym(void *handle, const char *symbol);
int wzsh_dlclose(void *handle);
char *wzsh_dlerror(void);

#ifndef WINZSH_SHIM_IMPL
#define dlopen  wzsh_dlopen
#define dlsym   wzsh_dlsym
#define dlclose wzsh_dlclose
#define dlerror wzsh_dlerror
#endif

#endif /* WINZSH_DLFCN_H */
