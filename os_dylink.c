/* The kernel's dylink.0 loader: dylink.c behind OsLoader. */
#include "os_dylink_internal.h"
#include "dylink.h"

#include <stdlib.h>
#include <string.h>

#include "wasm-rtos/fs.h"

/* A library added by bytes, and its module while processes are linked with it (decisions 2, 3). */
typedef struct Library
{
    const char* name;
    const uint8_t* bytes;
    uint32_t size;
    WmModule* module;
} Library;

static Library g_libraries[OS_DYLINK_MAX_LIBRARIES];
static uint32_t g_library_count;

static const char missing[] = "unlinkable: dylink.0 dependency is missing";

/* A library file open while processes are linked with it (decision 1), shared by its contents, with its module. */
typedef struct File
{
    OsFsImage image;
    WmModule* module;
} File;

static File g_files[OS_DYLINK_MAX_FILES];
static const char* g_directory;

/* Set by os_dylink_set_directory: a build that never calls it carries none of the files' code (kernel decision 3). */
static WmResult (*g_open_file)(const char* path, WmModule** out);

/* The last instance of a library's module went (every process linked with it freed): the module goes. */
static void library_unused(void* context, WmModule* module)
{
    ((Library*)context)->module = NULL;
    wm_module_free(module);
}

/* ... and a file's, which is closed with it. */
static void file_unused(void* context, WmModule* module)
{
    File* file = (File*)context;
    file->module = NULL;
    wm_module_free(module);
    os_fs_image_close(&file->image);
}

/* The file at path: an open one of the same contents, or opened now; its module lent. */
static WmResult open_file(const char* path, WmModule** out)
{
    OsFsStat stat;
    File* file = NULL;
    File* free_file = NULL;
    WmResult result;

    if (os_fs_stat(path, &stat) != OS_STATUS_OK || stat.type != OS_FS_TYPE_FILE)
        return missing;

    for (uint32_t i = 0; i < OS_DYLINK_MAX_FILES && file == NULL; ++i)
    {
        if (g_files[i].module == NULL)
        {
            if (free_file == NULL)
                free_file = &g_files[i];
        }
        else if (g_files[i].image.size == stat.size &&
                 os_fs_file_matches(path, g_files[i].image.bytes, g_files[i].image.size))
            file = &g_files[i];
    }
    if (file == NULL)
    {
        if (free_file == NULL)
            return "unlinkable: too many dylink.0 library files open";
        if (os_fs_image_open(path, &free_file->image) != OS_STATUS_OK)
            return missing;
        /* The engine's, shared by the processes linked with it; it goes with the last of their instances. */
        if ((result = wm_module_load(&free_file->module, NULL, free_file->image.bytes, free_file->image.size)) != NULL)
        {
            free_file->module = NULL;
            os_fs_image_close(&free_file->image);
            return result;
        }
        wm_module_on_unused(free_file->module, file_unused, free_file);
        file = free_file;
    }
    *out = file->module;
    return NULL;
}

/* Not "", ".", ".." nor a path: a name stays inside the directory. */
static int is_file_name(const char* name)
{
    return name[0] != '\0' && strchr(name, '/') == NULL && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

/* The directory's file of that name; missing when there is none. */
static WmResult open_in(const char* directory, const char* name, WmModule** out)
{
    char path[OS_FS_PATH_MAX];
    size_t length = strlen(directory), name_length = strlen(name);
    int slash = length == 0U || directory[length - 1U] != '/';
    if (length + (size_t)slash + name_length >= sizeof(path))
        return missing;
    memcpy(path, directory, length);
    if (slash)
        path[length] = '/';
    memcpy(path + length + (size_t)slash, name, name_length + 1U);
    return g_open_file(path, out);
}

/* A library added by bytes under that name, its module loaded by the first process and lent to the rest. */
static WmResult find_bytes(const char* name, WmModule** out)
{
    for (uint32_t i = 0; i < g_library_count; ++i)
    {
        Library* library = &g_libraries[i];
        if (strcmp(library->name, name) != 0)
            continue;
        if (library->module == NULL)
        {
            WmResult result = wm_module_load(&library->module, NULL, library->bytes, library->size);
            if (result != NULL)
            {
                library->module = NULL;
                return result;
            }
            wm_module_on_unused(library->module, library_unused, library);
        }
        *out = library->module;
        return NULL;
    }
    return missing;
}

/*
 * A library by a path (decision 4: dylink.c tries where runtime paths say) or by its name: the bytes added under
 * it, then the library directory. NULL with *out NULL when it is not there.
 */
static WmResult find(void* context, WmStore* store, const char* name, WmModule** out)
{
    WmResult result;
    (void)context;
    (void)store;
    *out = NULL;
    if (name[0] == '/')
        return g_open_file != NULL ? g_open_file(name, out) : missing;
    if (!is_file_name(name))
        return missing;
    result = find_bytes(name, out);
    if (result == missing && g_open_file != NULL && g_directory != NULL)
        result = open_in(g_directory, name, out);
    return result;
}

static WmResult build(void* context, WmStore* store, WmModule* program, const char* path, WmMemory* memory,
                      OsLoaderHost host, void* host_context, void** out_process, WmInstance** out_instance)
{
    DylinkOptions options;
    Dylink* process = NULL;
    WmResult result;
    (void)context;
    *out_process = NULL;
    *out_instance = NULL;
    if (!dylink_is(program))
        return os_not_mine;
    memset(&options, 0, sizeof(options));
    /* Back from swap: built on the memory the task's store kept (kernel decisions 17, 18). */
    options.memory = memory;
    options.store = store;
    options.find = find;
    options.host = host;
    options.host_context = host_context;
    options.stack_size = OS_DYLINK_STACK_SIZE;
    /* Where the program's runtime paths start from ($ORIGIN), when it was started by its path. */
    options.path = path;
    result = dylink_build(&process, program, &options);
    *out_process = process;
    *out_instance = process != NULL ? dylink_instance(process) : NULL;
    return result;
}

static WmResult start(void* process, WmRuntime* runtime) { return dylink_start((Dylink*)process, runtime); }

/* Its records; the instances, memory and table go with the task's store, the modules with their last instance. */
static void release(void* process) { dylink_free((Dylink*)process); }

const OsLoader os_dylink_loader = {&os_loader, build, start, release, NULL};

/* The loader alone, for the loader's own tests (os_dylink_internal.h), attached by itself. */
OsStatus os_dylink_add(void)
{
    return wm_part_attach(&os_dylink_loader.part) == NULL ? OS_STATUS_OK : OS_STATUS_OUT_OF_MEMORY;
}

OsStatus os_dylink_add_library(const char* name, const uint8_t* bytes, uint32_t size)
{
    if (name == NULL || name[0] == '\0' || bytes == NULL || size == 0U)
        return OS_STATUS_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < g_library_count; ++i)
        if (strcmp(g_libraries[i].name, name) == 0)
            return OS_STATUS_INVALID_ARGUMENT;
    if (g_library_count >= OS_DYLINK_MAX_LIBRARIES)
        return OS_STATUS_LIMIT_REACHED;
    g_libraries[g_library_count].name = name;
    g_libraries[g_library_count].bytes = bytes;
    g_libraries[g_library_count].size = size;
    ++g_library_count;
    return OS_STATUS_OK;
}

OsStatus os_dylink_set_directory(const char* path)
{
    if (path != NULL && (path[0] != '/' || strlen(path) >= OS_FS_PATH_MAX))
        return OS_STATUS_INVALID_ARGUMENT;
    g_directory = path;
    /* Files stay open while processes linked before use them; each closes with its last instance. Once
     * called, paths and the program's directory are looked at too (decision 4), with a directory or not. */
    g_open_file = open_file;
    return OS_STATUS_OK;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

static WmResult dl_library_attach(const WmPart* part)
{
    const OsDylinkLibrary* library = (const OsDylinkLibrary*)part;
    return os_dylink_add_library(library->name, library->bytes, library->size) == OS_STATUS_OK
               ? NULL
               : "invalid: a library name given twice, or no room for another";
}

static WmResult dl_directory_attach(const WmPart* part)
{
    return os_dylink_set_directory(((const OsDylinkDirectory*)part)->path) == OS_STATUS_OK ? NULL : "invalid: a directory path";
}

const WmPartKind os_dylink_library = {"dylink library", dl_library_attach, NULL};
const WmPartKind os_dylink_directory = {"dylink directory", dl_directory_attach, NULL};

