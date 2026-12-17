/* The kernel's dylink.0 loader: dylink.c behind OsLoader. */
#include "os_dylink_internal.h"
#include "dylink.h"

#include <stdlib.h>
#include <string.h>

#include "wasm-rtos/fs.h"

/*
 * A library's module in one engine, while processes of that engine are
 * linked with it (decisions 2, 3, 8): one a library and engine, shared by
 * the processes of that engine, going with the last of their instances.
 */
typedef struct Loaded
{
    struct Loaded* next;
    WmEngine* engine;
    WmModule* module;
    /* The list it is in, and the file whose image it reads (NULL: bytes added). */
    struct Loaded** list;
    struct File* file;
    /* The builds in progress that found it, a bit each (decision 9): kept for them, with no instance yet. */
    uint32_t builds;
} Loaded;

/* A library added by bytes, and its modules while processes are linked with it. */
typedef struct Library
{
    const char* name;
    const uint8_t* bytes;
    uint32_t size;
    Loaded* loaded;
} Library;

/* A library not found where it was looked for: the next place is tried. Its reason is the engine's looking. */
static int missing(WmEngine* engine)
{
    return wm_fail_in(engine, DYLINK_CODE_OF_DEPENDENCY_MISSING, DYLINK_REASON_DEPENDENCY_MISSING);
}

static int is_missing(WmEngine* engine, int result)
{
    return result == -WM_EUNLINKABLE && wm_last_reason_in(engine) == DYLINK_REASON_DEPENDENCY_MISSING;
}

/*
 * A library file open while processes are linked with it (decision 1): one
 * image by its contents for every engine, open while a module reads it.
 */
typedef struct File
{
    OsFsImage image;
    Loaded* loaded;
} File;

static struct
{
    Library libraries[OS_DYLINK_MAX_LIBRARIES];
    uint32_t library_count;
    const char* directory;
    /*
     * The files' code, set with the directory (os_dylink_set_directory):
     * a build that never sets one carries none of it, nor the file system's
     * (decision 10).
     */
    int (*open_file)(WmEngine* engine, const char* path, WmModule** out);
    /* A file's image, closed once no module reads it; and what an ended build found in the files. */
    void (*close_image)(struct File* file);
    void (*files_ended)(uint32_t bit);
} g_loader;

/* The file finder is optional, so its cache is linked only with that finder. */
static File g_file_cache[OS_DYLINK_MAX_FILES];

/*
 * Builds in progress, nested in the order they started (a finder may build
 * a process while looking for a library): the innermost is bit depth - 1.
 */
#define MAX_NESTED_BUILDS 32U
static uint32_t g_build_depth;

/* A module no process and no build in progress needs: it goes, and the file's image with its last module. */
static void release_module(Loaded* node)
{
    File* file = node->file;
    Loaded** at = node->list;
    while (*at != node)
        at = &(*at)->next;
    *at = node->next;
    wm_module_free(node->module);
    wm_allocate(node, 0);
    /* A file's node exists only once the files' code is set. */
    if (file != NULL && file->loaded == NULL)
        g_loader.close_image(file);
}

/* The last instance of a module went (every process of its engine linked with it freed): it goes, unless a
 * build in progress found it and may link it yet. */
static void loaded_unused(void* context, WmModule* module)
{
    Loaded* node = (Loaded*)context;
    (void)module;
    if (node->builds == 0U)
        release_module(node);
}

/* A build ended (decision 9): what it found and no process links nor another build in progress needs goes. */
static void settle(Loaded** list, uint32_t bit)
{
    Loaded* node = *list;
    while (node != NULL)
    {
        Loaded* next = node->next;
        node->builds &= ~bit;
        if (node->builds == 0U && wm_module_instance_count(node->module) == 0U)
            release_module(node);
        node = next;
    }
}

static void build_ended(uint32_t bit)
{
    for (uint32_t i = 0; i < g_loader.library_count; ++i)
        settle(&g_loader.libraries[i].loaded, bit);
    if (g_loader.files_ended != NULL)
        g_loader.files_ended(bit);
}

/* The module of list in engine: the one loaded, or loaded now from bytes, shared in that engine. */
static int load_in(WmEngine* engine, Loaded** list, File* file, const uint8_t* bytes, uint32_t size, WmModule** out)
{
    /* The build that looks: every find is made by one (os_dylink_loader's build). */
    uint32_t bit = 1U << (g_build_depth - 1U);
    Loaded* node;
    int result;
    for (node = *list; node != NULL; node = node->next)
        if (node->engine == engine)
        {
            node->builds |= bit;
            *out = node->module;
            return 0;
        }
    if ((node = (Loaded*)wm_allocate(NULL, sizeof(Loaded))) == NULL)
        return wm_fail_in(engine, WM_ENOMEM, WM_REASON_OUT_OF_MEMORY);
    if ((result = wm_module_load_in(engine, &node->module, bytes, size)) != 0)
    {
        wm_allocate(node, 0);
        return result;
    }
    node->engine = engine;
    node->list = list;
    node->file = file;
    node->builds = bit;
    node->next = *list;
    *list = node;
    wm_module_on_unused(node->module, loaded_unused, node);
    *out = node->module;
    return 0;
}

/* The files' part of a build's end and of a module's release (decision 10), set with the directory. */
static void files_ended(uint32_t bit)
{
    for (uint32_t i = 0; i < OS_DYLINK_MAX_FILES; ++i)
        settle(&g_file_cache[i].loaded, bit);
}

static void close_image(File* file) { os_fs_image_close(&file->image); }

/*
 * The file at path: an open image of the same contents, or opened now; its
 * module in engine lent. A file changed since keeps its old image for the
 * processes linked with it, and new ones open the new contents.
 */
static int open_file(WmEngine* engine, const char* path, WmModule** out)
{
    OsFsStat stat;
    File* file = NULL;
    File* free_file = NULL;
    int result;

    if (os_fs_stat(path, &stat) != 0 || stat.type != OS_FS_TYPE_FILE)
        return missing(engine);

    for (uint32_t i = 0; i < OS_DYLINK_MAX_FILES && file == NULL; ++i)
    {
        if (g_file_cache[i].loaded == NULL)
        {
            if (free_file == NULL)
                free_file = &g_file_cache[i];
        }
        else if (g_file_cache[i].image.size == stat.size &&
                 os_fs_file_matches(path, g_file_cache[i].image.bytes, g_file_cache[i].image.size))
            file = &g_file_cache[i];
    }
    if (file == NULL)
    {
        if (free_file == NULL)
            return wm_fail_in(engine, DYLINK_CODE_OF_TOO_MANY_FILES, DYLINK_REASON_TOO_MANY_FILES);
        if (os_fs_image_open(path, &free_file->image) != 0)
            return missing(engine);
        file = free_file;
    }
    result = load_in(engine, &file->loaded, file, file->image.bytes, file->image.size, out);
    /* Opened for nothing: no module reads it. */
    if (file->loaded == NULL)
        os_fs_image_close(&file->image);
    return result;
}

/* Not "", ".", ".." nor a path: a name stays inside the directory. */
static int is_file_name(const char* name)
{
    return name[0] != '\0' && strchr(name, '/') == NULL && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

/* The directory's file of that name; missing when there is none. */
static int open_in(WmEngine* engine, const char* directory, const char* name, WmModule** out)
{
    char path[OS_FS_PATH_MAX];
    size_t length = strlen(directory), name_length = strlen(name);
    int slash = length == 0U || directory[length - 1U] != '/';
    if (length + (size_t)slash + name_length >= sizeof(path))
        return missing(engine);
    memcpy(path, directory, length);
    if (slash)
        path[length] = '/';
    memcpy(path + length + (size_t)slash, name, name_length + 1U);
    return g_loader.open_file(engine, path, out);
}

/* A library added by bytes under that name, its module in engine loaded by the first process and lent to the rest. */
static int find_bytes(WmEngine* engine, const char* name, WmModule** out)
{
    for (uint32_t i = 0; i < g_loader.library_count; ++i)
    {
        Library* library = &g_loader.libraries[i];
        if (strcmp(library->name, name) == 0)
            return load_in(engine, &library->loaded, NULL, library->bytes, library->size, out);
    }
    return missing(engine);
}

/*
 * A library by a path (decision 4: dylink.c tries where runtime paths say) or by its name: the bytes added under
 * it, then the library directory. NULL with *out NULL when it is not there.
 */
static int find(void* context, WmStore* store, const char* name, WmModule** out)
{
    /* The process's engine: its modules, and the reasons of the search. */
    WmEngine* engine = wm_store_engine(store);
    int result;
    (void)context;
    *out = NULL;
    if (name[0] == '/')
        return g_loader.open_file != NULL ? g_loader.open_file(engine, name, out) : missing(engine);
    if (!is_file_name(name))
        return missing(engine);
    result = find_bytes(engine, name, out);
    if (is_missing(engine, result) && g_loader.open_file != 0 && g_loader.directory != 0)
        result = open_in(engine, g_loader.directory, name, out);
    return result;
}

static int build(void* context, WmStore* store, WmModule* program, const char* path, WmMemory* memory,
                      OsLoaderHost host, void* host_context, void** out_process, WmInstance** out_instance)
{
    DylinkOptions options;
    Dylink* process = NULL;
    int result;
    (void)context;
    *out_process = NULL;
    *out_instance = NULL;
    if (!dylink_is(program))
        return OS_NOT_MINE;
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
    /* The libraries this build finds are held for it until it ends (decision 9). */
    if (g_build_depth == MAX_NESTED_BUILDS)
        return wm_fail_in(wm_store_engine(store), DYLINK_CODE_OF_BUILDS_TOO_DEEP, DYLINK_REASON_BUILDS_TOO_DEEP);
    ++g_build_depth;
    result = dylink_build(&process, program, &options);
    build_ended(1U << (g_build_depth - 1U));
    --g_build_depth;
    *out_process = process;
    *out_instance = process != NULL ? dylink_instance(process) : NULL;
    return result;
}

static int start(void* process, WmRuntime* runtime) { return dylink_start((Dylink*)process, runtime); }

/* Its records; the instances, memory and table go with the task's store, the modules with their last instance. */
static void release(void* process) { dylink_free((Dylink*)process); }

const OsLoader os_dylink_loader = {&os_loader, build, start, release, NULL};

/* The loader alone, for the loader's own tests (os_dylink_internal.h), attached by itself. */
int os_dylink_add(void)
{
    return wm_part_attach(&os_dylink_loader.part) == 0 ? 0 : -WM_ENOMEM;
}

int os_dylink_add_library(const char* name, const uint8_t* bytes, uint32_t size)
{
    if (name == NULL || name[0] == '\0' || bytes == NULL || size == 0U)
        return -WM_EINVAL;
    /* The same library again (a kernel started again with its list) is the one kept; its name for other bytes is not. */
    for (uint32_t i = 0; i < g_loader.library_count; ++i)
        if (strcmp(g_loader.libraries[i].name, name) == 0)
            return g_loader.libraries[i].bytes == bytes && g_loader.libraries[i].size == size ? 0 : -WM_EINUSE;
    if (g_loader.library_count >= OS_DYLINK_MAX_LIBRARIES)
        return -WM_ELIMIT;
    g_loader.libraries[g_loader.library_count].name = name;
    g_loader.libraries[g_loader.library_count].bytes = bytes;
    g_loader.libraries[g_loader.library_count].size = size;
    ++g_loader.library_count;
    return 0;
}

int os_dylink_set_directory(const char* path)
{
    if (path != NULL && (path[0] != '/' || strlen(path) >= OS_FS_PATH_MAX))
        return -WM_EINVAL;
    g_loader.directory = path;
    /* Files stay open while processes linked before use them; each closes with its last instance. Once
     * called, paths and the program's directory are looked at too (decision 4), with a directory or not. */
    g_loader.open_file = open_file;
    g_loader.close_image = close_image;
    g_loader.files_ended = files_ended;
    return 0;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

/* A refused part fails in the engine it attaches to (the default one: these are the host's settings). */
static int dl_library_attach(WmEngine* engine, const WmPart* part)
{
    const OsDylinkLibrary* library = (const OsDylinkLibrary*)part;
    int status = os_dylink_add_library(library->name, library->bytes, library->size);
    if (status == -WM_EINUSE)
        return wm_fail_in(engine, DYLINK_CODE_OF_LIBRARY_TWICE, DYLINK_REASON_LIBRARY_TWICE);
    if (status == -WM_ELIMIT)
        return wm_fail_in(engine, DYLINK_CODE_OF_TOO_MANY_LIBRARIES, DYLINK_REASON_TOO_MANY_LIBRARIES);
    return status ? wm_fail_in(engine, DYLINK_CODE_OF_LIBRARY_EMPTY, DYLINK_REASON_LIBRARY_EMPTY) : 0;
}

static int dl_directory_attach(WmEngine* engine, const WmPart* part)
{
    return os_dylink_set_directory(((const OsDylinkDirectory*)part)->path) == 0
               ? 0
               : wm_fail_in(engine, DYLINK_CODE_OF_DIRECTORY_PATH, DYLINK_REASON_DIRECTORY_PATH);
}

const WmPartKind os_dylink_library = {.name = "dylink library", .attach = dl_library_attach, .default_engine = 1};
const WmPartKind os_dylink_directory = {.name = "dylink directory", .attach = dl_directory_attach, .default_engine = 1};

