/*
 * What the dylink.0 parts attach (os_dylink.h: the loader, libraries, the directory):
 * a host lists parts; the loader's own tests and white-box checks call
 * these.
 */
#ifndef OS_DYLINK_INTERNAL_H
#define OS_DYLINK_INTERNAL_H

#include "os_dylink.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The loader joins the kernel (after os_init: os_shutdown forgets loaders). */
int os_dylink_add(void);

/*
 * A shared library under the name programs list as needed. The name and the
 * bytes stay the caller's and must stay valid while programs use them; the
 * module of them is parsed once in each engine and shared by that engine's
 * processes linked with it (decisions 2, 3, 8): the engine's, charged to no
 * task, freed with its last instance. Libraries outlive os_shutdown: the
 * same name, bytes and size again is the library kept (0); the name for
 * other bytes is refused (-WM_EINUSE), as is one more than
 * OS_DYLINK_MAX_LIBRARIES (-WM_ELIMIT) and no name or bytes (-WM_EINVAL).
 */
int os_dylink_add_library(const char* name, const uint8_t* bytes, uint32_t size);

/*
 * The directory of libraries (decision 1): a program, or a library, needing
 * libui.so gets <path>/libui.so, unless a library was added by bytes under
 * that name; before both, where its runtime paths say (decision 4: clang
 * -Wl,-rpath,'$ORIGIN/lib', "$ORIGIN" the directory of the module that
 * needs it). Once called, library files are opened at all: the directory's
 * and those paths; NULL then leaves no directory. The file is opened when a
 * program links it, mapped where the file system can (run in place) and
 * read into RAM otherwise; processes linked with a file of the same
 * contents share its image, whatever their engine, and a module of it in
 * each engine; the image is closed with the last module that reads it
 * (every process swapped out or ended). A name "", "." or ".." is not
 * opened. The path, absolute, stays the caller's; a new one is for
 * programs linked after.
 */
int os_dylink_set_directory(const char* path);

#ifdef __cplusplus
}
#endif

#endif
