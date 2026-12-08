/*
 * dylink.0 programs on the wasm-rtos kernel: a loader (kernel decision 16)
 * that builds a program and the shared libraries it needs into its task.
 * A host that lists the loader (os_dylink_loader, wm.h) has it; one that does not,
 * none of it.
 */
#ifndef OS_DYLINK_H
#define OS_DYLINK_H

#include "dylink.h"
#include "wasm-rtos/os.h"

#ifdef __cplusplus
extern "C" {
#endif

/* OsDylinkLibrary parts kept at most. */
#ifndef OS_DYLINK_MAX_LIBRARIES
#define OS_DYLINK_MAX_LIBRARIES 16U
#endif
/* The stack in each process's linear memory, after every module's data. */
#ifndef OS_DYLINK_STACK_SIZE
#define OS_DYLINK_STACK_SIZE (64U * 1024U)
#endif

/* Library files open at once, shared by the processes linked with them. */
#ifndef OS_DYLINK_MAX_FILES
#define OS_DYLINK_MAX_FILES 8U
#endif

/*
 * Parts of a host's list (wm.h): the loader (an OsLoader), libraries by
 * bytes, the directory of library files; with dylink.h's import paths and
 * providers.
 *
 *     static const OsDylinkLibrary libm = {&os_dylink_library, "libm.so", libm_wasm, sizeof libm_wasm};
 *     static const OsDylinkDirectory lib = {&os_dylink_directory, "/sd/lib"};
 *     static const WmPart* const parts[] = {&os_dylink_loader.part, &libm.part, &lib.part, &dylink_import_paths};
 */
extern const OsLoader os_dylink_loader;
/*
 * A shared library under the name programs list as needed. The name and the
 * bytes stay valid while programs use them; the module of them is parsed
 * once and shared by the processes linked with it (decisions 2, 3). A name
 * listed again fails, as one past OS_DYLINK_MAX_LIBRARIES.
 */
typedef struct OsDylinkLibrary
{
    WmPart part;
    const char* name;
    const uint8_t* bytes;
    uint32_t size;
} OsDylinkLibrary;
/*
 * The directory of libraries (decision 1): libui.so is <path>/libui.so
 * unless a library was listed by bytes under that name; before both, where
 * a module's runtime paths say (decision 4: -Wl,-rpath,'$ORIGIN/lib').
 * Listed, library files are opened at all (path NULL: only the runtime
 * paths); a file is mapped where the file system can (run in place) and
 * read into RAM otherwise, shared by processes linked with the same
 * contents. The path is absolute.
 */
typedef struct OsDylinkDirectory
{
    WmPart part;
    const char* path;
} OsDylinkDirectory;
extern const WmPartKind os_dylink_library, os_dylink_directory;

#ifdef __cplusplus
}
#endif

#endif
