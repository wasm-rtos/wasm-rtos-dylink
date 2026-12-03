/*
 * What a C library linked as a shared library asks of the loader, without
 * one: with RUNTIME, a library with read-only and writable data (built with
 * -mextended-const, the second segment is placed at __memory_base plus its
 * offset: an extended constant expression), taking
 * the heap's start through GOT.mem (extern char __heap_base[]), and
 * calling a WASI function the kernel does not have (an ENOSYS of the
 * import's type). Without: a program using them.
 */
#include <stdint.h>

#ifdef RUNTIME
extern char __heap_base[];

__attribute__((import_module("wasi_snapshot_preview1"), import_name("fd_advise"))) extern int32_t
fd_advise(int32_t fd, int64_t offset, int64_t length, int32_t advice);

static const char g_text[] = "runtime";
int runtime_value = 5;

/* Read-only data and writable data: 7 + 5. */
int runtime_data(void)
{
    int length = 0;
    while (g_text[length])
        ++length;
    return length + runtime_value;
}

/* Where the heap starts: past the library's data and the stack. */
uintptr_t runtime_heap(void) { return (uintptr_t)__heap_base; }

int runtime_advise(void) { return fd_advise(0, 0, 0, 0); }
#else
extern int runtime_value;
extern int runtime_data(void);
extern uintptr_t runtime_heap(void);
extern int runtime_advise(void);

/* 52 (ENOSYS) + 12 (both data segments) = 64, when the heap starts past the library's data. */
int app_main(void) { return runtime_heap() > (uintptr_t)&runtime_value ? runtime_advise() + runtime_data() : -1; }

void _start(void) { app_main(); }
#endif
