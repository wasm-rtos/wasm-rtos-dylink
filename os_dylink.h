/*
 * dylink.0 programs on the wasm-rtos kernel: a loader (kernel decision 16)
 * that builds a program and the shared libraries it needs into its task.
 * A build that calls os_dylink_add has it; one that does not, none of it.
 */
#ifndef OS_DYLINK_H
#define OS_DYLINK_H

#include "os.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Libraries os_dylink_add_library keeps at most. */
#ifndef OS_DYLINK_MAX_LIBRARIES
#define OS_DYLINK_MAX_LIBRARIES 16U
#endif
/* The stack in each process's linear memory, after every module's data. */
#ifndef OS_DYLINK_STACK_SIZE
#define OS_DYLINK_STACK_SIZE (64U * 1024U)
#endif

/* The loader joins the kernel (after os_init: os_shutdown forgets loaders). */
OsStatus os_dylink_add(void);
/*
 * A shared library under the name programs list as needed. The name and the
 * bytes stay the caller's and must stay valid while programs use them; the
 * module of them is parsed once and shared by the processes linked with it
 * (decisions 2, 3): the engine's, charged to no task, freed with its last
 * instance. A name given again is refused.
 */
OsStatus os_dylink_add_library(const char* name, const uint8_t* bytes, uint32_t size);

/* Library files open at once, shared by the processes linked with them. */
#ifndef OS_DYLINK_MAX_FILES
#define OS_DYLINK_MAX_FILES 8U
#endif
/*
 * The directory of libraries (decision 1): a program, or a library, needing
 * libui.so gets <path>/libui.so, unless a library was added by bytes under
 * that name; before both, where its runtime paths say (decision 4: clang
 * -Wl,-rpath,'$ORIGIN/lib', "$ORIGIN" the directory of the module that
 * needs it). Once called, library files are opened at all: the directory's
 * and those paths; NULL then leaves no directory. The file is opened when a
 * program links it, mapped where the file system can (run in place) and
 * read into RAM otherwise; processes linked with a file of the same
 * contents share it and its module, closed with the module's last instance
 * (every process swapped out or ended). A name "", "." or ".." is not
 * opened. The path, absolute, stays the caller's; a new one is for
 * programs linked after.
 */
OsStatus os_dylink_set_directory(const char* path);
/*
 * An extension of ours (decision 4), linked only when called: a program
 * may name a library by the module of its imports, a path or a name ending
 * in ".so" (import_module("lib/libui.so")), when the host has no such
 * function. Such a program links only on wasm-rtos.
 */
void os_dylink_import_paths_add(void);

#ifdef __cplusplus
}
#endif

#endif
