/*
 * dylink.0 on wm.h alone (dylink.c), then as a loader of the kernel
 * (os_dylink.c): a program built with clang -pie and its library built
 * with -shared, calls both ways, data and function pointers through the
 * shared memory and table, fuel across modules, a process per task, and a
 * linked task saved in the middle of its work and read into another.
 */
#include "dylink.h"
#include "os_dylink_internal.h"
#include "os_internal.h"
#include "os_kernel.h" /* white-box: what the kernel's parts attach */
#include "wasm-rtos/fs.h"
#if WM_STORE_BYTES
#include "wm_internal.h" /* white-box: a second engine, and the modules an instance links */
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The kernel as the tests need it: its objects, and the dylink.0 loader. */
static const WmPart* const g_kernel[] = {&os_all_objects};
static const WmPart* const g_dylink[] = {&os_all_objects, &os_dylink_loader.part};

typedef struct Binary
{
    uint8_t* bytes;
    uint32_t size;
} Binary;

static int g_failures;
static Binary g_library;
/* The program linked with --import-memory: the loader makes its memory. */
static Binary g_import;

static void check(int ok, const char* what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    g_failures += !ok;
}

/* The interpreter's memory in use (wm_set_allocator), to see a library's module parsed or not (decision 2). */
static size_t g_live;

static void* counted(void* pointer, size_t size)
{
    size_t* header = pointer ? (size_t*)pointer - 2 : NULL;
    size_t* moved;
    if (header)
        g_live -= header[0];
    if (size == 0)
    {
        free(header);
        return NULL;
    }
    if (!(moved = (size_t*)realloc(header, size + 2 * sizeof(size_t))))
    {
        if (header)
            g_live += header[0];
        return NULL;
    }
    moved[0] = size;
    g_live += size;
    return moved + 2;
}

#if WM_STORE_BYTES
/* A second engine's memory, counted with the default engine's (wm_engine_new, decision 67 of the interpreter). */
static const WmAllocatorPart g_counted_other = {&wm_allocator, counted};
#endif

/* What the library's parsed module takes. */
static size_t module_bytes(void)
{
    size_t before = g_live, size;
    WmModule* module = NULL;
    if (wm_module_load(&module, NULL, g_library.bytes, g_library.size))
        return 0;
    size = g_live - before;
    wm_module_free(module);
    return size;
}

static int load(const char* path, Binary* out)
{
    FILE* file = fopen(path, "rb");
    long size;
    out->bytes = NULL;
    if (!file || fseek(file, 0, SEEK_END) || (size = ftell(file)) <= 0 || fseek(file, 0, SEEK_SET))
    {
        if (file)
            fclose(file);
        return 0;
    }
    out->bytes = (uint8_t*)malloc((size_t)size);
    out->size = (uint32_t)size;
    if (!out->bytes || fread(out->bytes, 1, (size_t)size, file) != (size_t)size)
        out->size = 0;
    fclose(file);
    return out->size != 0;
}

/* A state snapshot in RAM. */
static struct
{
    uint8_t bytes[1 << 16];
    uint32_t length, at;
} g_state;

static int state_put(void* context, const void* data, uint32_t size)
{
    (void)context;
    if (g_state.length + size > sizeof(g_state.bytes))
        return wm_fail(WM_ENOMEM, WM_REASON_NONE); /* state too large */
    memcpy(g_state.bytes + g_state.length, data, size);
    g_state.length += size;
    return 0;
}

static int state_get(void* context, void* data, uint32_t size)
{
    (void)context;
    if (g_state.at + size > g_state.length)
        return wm_fail(WM_EIO, WM_REASON_NONE); /* state too short */
    memcpy(data, g_state.bytes + g_state.at, size);
    g_state.at += size;
    return 0;
}

/* A page store in RAM: slots of one frame each. */
#define SLOTS 128
static uint8_t g_slots[SLOTS][4096];

static int64_t slot_write(const WmObject* self, uint32_t method, const uint32_t* args)
{
    uint32_t slot = args[0];
    const void* frame = wm_args_pointer(args + 1);
    (void)self, (void)method;
    memcpy(g_slots[slot], frame, sizeof(g_slots[slot]));
    return 0;
}

static int64_t slot_read(const WmObject* self, uint32_t method, const uint32_t* args)
{
    uint32_t slot = args[0];
    void* frame = wm_args_pointer(args + 1);
    (void)self, (void)method;
    memcpy(frame, g_slots[slot], sizeof(g_slots[slot]));
    return 0;
}

static const WmMethodCall slot_calls[] = {slot_write, slot_read, NULL, NULL, NULL, NULL};
static const WmObject slot_io = {&os_page_io, slot_calls};

/* A finder that keeps nothing: each process's library is loaded in its store and goes with it. */
static int find(void* context, WmStore* store, const char* name, WmModule** out)
{
    (void)context;
    if (strcmp(name, "library.so"))
        return DYLINK_FAIL(DEPENDENCY_MISSING); /* no such library */
    return wm_module_load(out, store, g_library.bytes, g_library.size);
}

static WmFunc* function(WmInstance* instance, const char* name)
{
    WmExtern found;
    return wm_instance_export(instance, name, (uint32_t)strlen(name), &found) ? NULL : found.as.func;
}

static uint32_t call(WmRuntime* runtime, WmInstance* instance, const char* name, uint32_t argument, int* ok)
{
    uint32_t value = UINT32_MAX;
    WmFunc* f = function(instance, name);
    *ok = f && wm_call(runtime, f, &argument, &value) == 0;
    return value;
}

#if WM_STORE_BYTES
typedef struct NestedLoad
{
    WmModule* program;
    WmStore* store;
    unsigned builds;
} NestedLoad;

static int find_nested(void* context, WmStore* store, const char* name, WmModule** out)
{
    NestedLoad* nested = context;
    DylinkOptions options = {.find = find, .store = nested->store, .stack_size = 16u * 1024u};
    Dylink* process = NULL;
    int result = dylink_build(&process, nested->program, &options);
    dylink_free(process);
    ++nested->builds;
    return result ? result : find(NULL, store, name, out);
}

static void nested_loads(WmModule* module)
{
    WmStore* reference = wm_store_new(NULL);
    WmStore* outside = wm_store_new(NULL);
    WmStore* inside = wm_store_new(NULL);
    NestedLoad nested = {module, inside, 0};
    DylinkOptions options = {.find = find, .store = reference, .stack_size = 16u * 1024u};
    Dylink *plain = NULL, *outer = NULL;
    int ready = reference && outside && inside && !dylink_build(&plain, module, &options);
    options.context = &nested;
    options.find = find_nested;
    options.store = outside;
    check(ready && !dylink_build(&outer, module, &options) && nested.builds &&
          wm_store_bytes(outside) == wm_store_bytes(reference),
          "a nested linker build leaves subsequent records charged to the original process");
    dylink_free(outer);
    dylink_free(plain);
    wm_store_free(inside);
    wm_store_free(outside);
    wm_store_free(reference);
}
#endif

/* dylink.c alone, on the interpreter. */
static void alone(const Binary* app)
{
    /* The host's own store, for its runtimes; the process makes one of its own until it is given this. */
    WmStore* runtimes = wm_store_new(NULL);
    WmRuntime* runtime = wm_runtime_new(runtimes, 64u * 1024u, 1024u);
    WmModule* module = NULL;
    Dylink* process = NULL;
    WmInstance* instance;
    DylinkOptions options = {NULL, find, NULL, NULL, 16u * 1024u, NULL};
    uint32_t value = 0, argument = 5, attempts;
    int result;
    int ok;

    check(!wm_module_load(&module, NULL, app->bytes, app->size) && dylink_is(module), "the program has dylink.0");
    check(dylink_build(&process, module, &options) == 0 && (instance = dylink_instance(process)) != 0,
          "built with its library, none of their code run");
    if (!process || !dylink_instance(process))
        return;
    instance = dylink_instance(process);
    check(dylink_start(process, runtime) == 0 && dylink_start(process, runtime) == 0,
          "started once; again does nothing");
    wm_set_fuel(runtime, 1);
    result = wm_call(runtime, function(instance, "app_main"), &argument, &value);
    for (attempts = 0; attempts < 2000 && result == WM_STOP_FUEL; ++attempts)
    {
        wm_set_fuel(runtime, 1);
        result = wm_resume(runtime, &value);
    }
    check(result == 0 && value == 42, "fuel of one instruction at a time, across a call into the library");
    wm_disable_fuel(runtime);
    check(call(runtime, instance, "app_name_char", 1, &ok) == 'V' && ok,
          "the library returns a const char pointer through the shared memory");
    check(call(runtime, instance, "app_struct", 0, &ok) == 41 && ok, "the program passes a struct pointer");
    check(call(runtime, instance, "app_callback", 0, &ok) == 17 && ok,
          "the library calls the program's function pointer through the shared table");
    check(call(runtime, instance, "app_counter", 0, &ok) == 2 && ok, "the library keeps its data between calls");
    dylink_free(process);

    /* As the kernel swaps: stopped inside the library, its state kept, the store released to its memory. */
    {
        WmStore* store = wm_store_new(NULL);
        WmRuntime* again = wm_runtime_new(runtimes, 64u * 1024u, 1024u);
        WmMemory* kept;
        value = 0;
        g_state.length = g_state.at = 0;
        process = NULL;
        options.store = store;
        check(dylink_build(&process, module, &options) == 0 && dylink_start(process, runtime) == 0,
              "a process built again in a store of the host's, for a swap");
        instance = dylink_instance(process);
        wm_set_fuel(runtime, 20000);
        result = wm_call(runtime, function(instance, "app_saved"), NULL, &value);
        check(result == WM_STOP_FUEL && wm_snapshot_write_state(runtime, instance, state_put, NULL) == 0,
              "stopped in the library's work, its state written");
        {
            size_t with_records = wm_store_bytes(store);
            dylink_free(process);
            /* Counted only where the interpreter counts a store's bytes. */
            check(!WM_STORE_BYTES || wm_store_bytes(store) < with_records,
                  "the process's records were the store's, and went with it");
        }
        wm_store_release(store);
        kept = wm_store_memory(store, 0);
        check(kept != NULL && wm_store_memory(store, 1) == NULL && wm_module_instance_count(module) == 0,
              "the process freed, the store released: only the memory is left in it");
        wm_runtime_free(runtime);
        runtime = again;
        options.memory = kept;
        process = NULL;
        check(dylink_build(&process, module, &options) == 0 && wm_instance_memory(dylink_instance(process)) == kept &&
                  wm_snapshot_read(runtime, dylink_instance(process), state_get, NULL) == 0,
              "built on the kept memory, nothing run, nothing written into it; the state read over it");
        options.memory = NULL;
        options.store = NULL;
        wm_disable_fuel(runtime);
        check(wm_resume(runtime, &value) == 0 && value == 2,
              "it goes on and ends with the library's count it had: the library's data was not written again");
        dylink_free(process);
        wm_store_free(store);
    }
    wm_module_free(module);
    wm_runtime_free(runtime);
    wm_store_free(runtimes);
}

/* A stream in RAM, for the whole system. */
typedef struct Stream
{
    uint8_t* bytes;
    uint32_t size;
    uint32_t at;
} Stream;

static int stream_write(void* context, const void* data, uint32_t size)
{
    Stream* s = (Stream*)context;
    uint8_t* more = (uint8_t*)realloc(s->bytes, s->size + size);
    if (!more)
        return -WM_ENOMEM;
    memcpy(more + s->size, data, size);
    s->bytes = more;
    s->size += size;
    return 0;
}

static int stream_read(void* context, void* data, uint32_t size)
{
    Stream* s = (Stream*)context;
    if (size > s->size - s->at)
        return -WM_ETOOLONG;
    memcpy(data, s->bytes + s->at, size);
    s->at += size;
    return 0;
}

static const Binary* g_app;

/* The host's module of a task it created, by the task's name. */
static int find_module(void* context, const char* name, const uint8_t** out_bytes, uint32_t* out_size)
{
    (void)context, (void)name;
    *out_bytes = g_app->bytes;
    *out_size = g_app->size;
    return 0;
}

static uint32_t run_to_end(OsTaskHandle task)
{
    OsValue value = {0};
    int status = 0;
    for (uint32_t i = 0; status == 0 && i < 4000U && task && os_task_get_state(task) != OS_TASK_DEAD; ++i)
        status = os_schedule();
    if (!task || os_task_get_state(task) != OS_TASK_DEAD || os_task_get_return_value(task, &value) != 0 ||
        value.type != OS_VALUE_TYPE_I32)
        return 0;
    return value.value.i32;
}

static OsTaskHandle task_of(const Binary* app, const char* entry, const char* name)
{
    OsTaskHandle task = NULL;
    if (os_task_create(&task, app->bytes, app->size, entry, name, 64U * 1024U, OS_TASK_PRIORITY_NORMAL) != 0)
        return NULL;
    return task;
}

/* What making a task of the program adds to the interpreter's memory. */
static size_t task_cost(const Binary* app, const char* name, OsTaskHandle* out)
{
    size_t before = g_live;
    *out = task_of(app, "app_counter", name);
    return *out ? g_live - before : 0U;
}

/* Decision 2: a library's module is parsed once for every process linked with it, and goes with the last. What the second costs. */
static size_t shared_module(const Binary* app, const char* what)
{
    OsTaskHandle warm, a, b, c;
    size_t library = module_bytes(), base, first, second, again;
    char line[160];
    /* The kernel's own lasting things (host functions) made once, before anything is measured. */
    if ((warm = task_of(app, "app_counter", "warm")) != NULL)
        os_task_delete(warm);
    wm_code_cache_trim(0U);
    base = g_live;
    first = task_cost(app, "first", &a);
    second = task_cost(app, "second", &b);
    snprintf(line, sizeof(line), "%s: the second task takes the first's module (%zu and %zu bytes; the module %zu, more once predecoded)",
             what, first, second, library);
    check(a && b && library > 0U && first >= second + library, line);
    if (a)
        os_task_delete(a);
    check(b && os_task_get_state(b) != OS_TASK_DEAD && run_to_end(b) == 2U,
          "the first freed, the module stays with the second, which runs to its end");
    if (b)
        os_task_delete(b);
    wm_code_cache_trim(0U);
    check(g_live == base, "the last freed, the module goes");
    again = task_cost(app, "again", &c);
    check(c && again == first, "the next task parses it again");
    if (c)
        os_task_delete(c);
    return second;
}

/* What a task linked with a library already parsed costs, by bytes and from files: the same, none parses it. */
static size_t g_second_by_bytes, g_second_mapped, g_second_read;

/* A file system in RAM for decision 1: it maps its files or not, and counts what is opened and read whole. */
typedef struct TestFile
{
    const char* name;
    const uint8_t* bytes;
    uint32_t size;
    uint32_t opens;
} TestFile;

static struct
{
    TestFile files[12];
    int maps;
    uint32_t whole_reads;
} g_fs;

static TestFile* fs_file(const char* path)
{
    for (uint32_t i = 0; i < 12U; ++i)
        if (g_fs.files[i].name && strcmp(g_fs.files[i].name, path) == 0)
            return &g_fs.files[i];
    return NULL;
}

/* Called once when dep.so is looked at, inside a build's search: a build nested in it (decision 9). */
static void (*g_dep_stat_hook)(void);
/* dep.so not there while set. */
static int g_hide_dep;

static int fs_stat(void* context, const char* path, OsFsStat* out)
{
    TestFile* file;
    (void)context;
    if (strcmp(path, "lib/dep.so") == 0 && g_dep_stat_hook)
    {
        void (*hook)(void) = g_dep_stat_hook;
        g_dep_stat_hook = NULL;
        hook();
    }
    file = g_hide_dep && strcmp(path, "lib/dep.so") == 0 ? NULL : fs_file(path);
    out->type = file ? OS_FS_TYPE_FILE : OS_FS_TYPE_DIRECTORY;
    out->size = file ? file->size : 0U;
    return file || path[0] == '\0' || strcmp(path, "lib") == 0 ? 0 : -WM_ENOTFOUND;
}

static int fs_open(void* context, const char* path, void** out)
{
    TestFile* file = fs_file(path);
    (void)context;
    if (!file)
        return -WM_ENOTFOUND;
    ++file->opens;
    *out = file;
    return 0;
}

static int fs_read(void* context, void* handle, uint64_t offset, void* buffer, uint32_t length, uint32_t* out)
{
    TestFile* file = (TestFile*)handle;
    (void)context;
    *out = offset >= file->size ? 0U : (uint32_t)(file->size - offset < length ? file->size - offset : length);
    memcpy(buffer, file->bytes + offset, *out);
    g_fs.whole_reads += offset == 0U && *out == file->size;
    return 0;
}

static void fs_close(void* context, void* handle) { (void)context, (void)handle; }

static int fs_read_dir(void* context, const char* path, uint32_t index, OsFsDirEntry* out)
{
    (void)context, (void)path, (void)index, (void)out;
    return -WM_ENOTFOUND;
}

static const uint8_t* fs_map(void* context, void* handle, uint64_t* out_size)
{
    TestFile* file = (TestFile*)handle;
    (void)context;
    *out_size = file->size;
    return g_fs.maps ? file->bytes : NULL;
}

static const OsFsDriver g_fs_driver = {fs_stat, fs_open, fs_read, fs_close, fs_read_dir, fs_map};

static void with_card(void)
{
    os_init(g_kernel, WM_COUNT(g_kernel));
    os_processes_add();
    os_dylink_add();
    os_fs_mount("/sd", &g_fs_driver, NULL);
}

/* Decision 1: libraries from a directory of the file system. */
static void directory(const Binary* app)
{
    static const OsPageStore store = {&os_page_store, 0U, &slot_io, SLOTS, 8U, NULL};
    OsTaskHandle a, b, swapped, patched = NULL;
    uint32_t before;
    uint8_t* changed = (uint8_t*)malloc(g_library.size + 5U);
    uint8_t* renamed = (uint8_t*)malloc(app->size);
    static const uint8_t custom[5] = {0x00, 0x03, 0x01, 'x', 0x00};

    memset(&g_fs, 0, sizeof(g_fs));
    g_fs.files[0] = (TestFile){"lib/library.so", g_library.bytes, g_library.size, 0U};
    g_fs.files[1] = (TestFile){"rary.so", g_library.bytes, g_library.size, 0U};
    with_card();
    /* Before any directory (decision 10): the files' code is not set, a library only by bytes, no file opened. */
    check(task_of(app, "app_counter", "no-directory") == NULL && wm_last_reason() == DYLINK_REASON_DEPENDENCY_MISSING &&
              g_fs.files[0].opens == 0U,
          "no directory set: a library not added by bytes is missing, the card's file is never opened");
    check(os_dylink_set_directory("") == -WM_EINVAL &&
              os_dylink_set_directory("sd/lib") == -WM_EINVAL &&
              os_dylink_set_directory("/sd/lib") == 0 && g_fs.files[0].opens == 0U,
          "a directory of libraries, absolute; nothing opened when it is set");

    g_fs.maps = 1;
    check(run_to_end(task_of(app, "app_counter", "mapped")) == 2U && g_fs.files[0].opens > 0U && g_fs.whole_reads == 0U,
          "a library from the directory where the file system maps it: run in place, nothing read");

    g_fs.maps = 0;
    a = task_of(app, "app_counter", "read-a");
    b = task_of(app, "app_counter", "read-b");
    check(a && b && g_fs.whole_reads == 1U, "where it cannot map, read into RAM once: two processes share the copy");
    check(run_to_end(a) == 2U && run_to_end(b) == 2U, "both run, each with the library's data of its own");
    os_task_delete(a);
    os_task_delete(b);
    check(run_to_end(task_of(app, "app_counter", "read-c")) == 2U && g_fs.whole_reads == 2U,
          "their processes freed, the copy went: the next one reads the file again");
    g_fs.maps = 1;
    g_second_mapped = shared_module(app, "a file of the directory, mapped");
    g_fs.maps = 0;
    g_second_read = shared_module(app, "a file of the directory, read into RAM");

    check(os_page_store_set(&store) == 0, "a page store");
    swapped = task_of(app, "app_saved", "swapped");
    before = g_fs.whole_reads;
    check(swapped && os_schedule() == 0 && os_task_swap_out(swapped) == 0,
          "a task linked with the card's library stopped in its work and swapped out");
    if (changed)
    {
        memcpy(changed, g_library.bytes, g_library.size);
        memcpy(changed + g_library.size, custom, sizeof(custom));
        g_fs.files[0].bytes = changed;
        g_fs.files[0].size = g_library.size + (uint32_t)sizeof(custom);
    }
    check(swapped && os_task_swap_in(swapped) != 0 && os_task_is_swapped(swapped) &&
              g_fs.whole_reads == before + 1U,
          "the file changed on the card while it was out: refused, the task stays swapped out with its state");
    g_fs.files[0].bytes = g_library.bytes;
    g_fs.files[0].size = g_library.size;
    check(swapped && os_task_swap_in(swapped) == 0 && g_fs.whole_reads == before + 2U &&
              run_to_end(swapped) == 2U,
          "the same file again: it comes back, its library read again (the copies went with the processes), and ends");

    /* "library.so" made "../rary.so" in the program's dylink.0: /sd/lib/../rary.so is a file, and is not opened. */
    for (uint32_t i = 0; renamed && i + 10U <= app->size; ++i)
        if (memcmp(app->bytes + i, "library.so", 10U) == 0)
        {
            memcpy(renamed, app->bytes, app->size);
            memcpy(renamed + i, "../rary.so", 10U);
            os_task_create(&patched, renamed, app->size, "app_counter", "patched", 64U * 1024U,
                           OS_TASK_PRIORITY_NORMAL);
            break;
        }
    check(renamed && patched == NULL && g_fs.files[1].opens == 0U,
          "a needed name that is a path does not leave the directory");


    /* Changed on the card while a process runs its library: the next one gets a module of the new contents. */
    {
        OsTaskHandle old = task_of(app, "app_counter", "old"), fresh = NULL;
        uint32_t reads = g_fs.whole_reads;
        if (changed)
        {
            g_fs.files[0].bytes = changed;
            g_fs.files[0].size = g_library.size + (uint32_t)sizeof(custom);
            fresh = task_of(app, "app_counter", "new");
        }
        check(old && fresh && g_fs.whole_reads == reads + 1U, "the file changed: the next process reads it, a new module");
        check(old && fresh && run_to_end(old) == 2U && run_to_end(fresh) == 2U,
              "the one before runs on with the module it had, the new one with its own");
        g_fs.files[0].bytes = g_library.bytes;
        g_fs.files[0].size = g_library.size;
        if (old)
            os_task_delete(old);
        if (fresh)
            os_task_delete(fresh);
    }

    check(os_dylink_set_directory("/sd/none") == 0 && task_of(app, "app_counter", "missing") == NULL,
          "no such file in the directory: the program does not load");
    os_dylink_set_directory(NULL);
    os_shutdown();
    free(changed);
    free(renamed);
}

/* A process of the loader built directly in store, NULL when it fails. */
static void* build_in(WmStore* store, WmModule* program)
{
    void* process = NULL;
    WmInstance* instance = NULL;
    if (store && program &&
        os_dylink_loader.build(NULL, store, program, NULL, NULL, NULL, NULL, &process, &instance) == 0 && instance)
        return process;
    if (process)
        os_dylink_loader.free(process);
    return NULL;
}

/* A process and its store, gone. */
static void drop(void** process, WmStore** store)
{
    if (*process)
        os_dylink_loader.free(*process);
    wm_store_free(*store);
    *process = NULL;
    *store = NULL;
}

#if WM_STORE_BYTES
/* ---- Two engines (decision 8): a library's module in each, one image of a file for both ---- */

/* The library a process's program is linked with: the module of the instance its imports come from. */
static WmModule* library_of(void* process)
{
    WmInstance* main = process ? dylink_instance((Dylink*)process) : NULL;
    for (uint32_t i = 0; main && i < main->module->func_imports; ++i)
        if (main->funcs[i] && main->funcs[i]->instance && main->funcs[i]->instance != main)
            return main->funcs[i]->instance->module;
    return NULL;
}

/* The program's library.so from the card: one image of each contents, a module of it in each engine. */
static void engines_files(const Binary* app)
{
    static const uint8_t custom[5] = {0x00, 0x03, 0x01, 'x', 0x00};
    WmEngine* other = wm_engine_new();
    WmModule* program = NULL;
    WmModule* other_program = NULL;
    WmModule *lib_default, *lib_other, *lib_new = NULL;
    WmStore *sd1 = wm_store_new(NULL), *sd2 = wm_store_new(NULL), *sd3 = wm_store_new(NULL);
    WmStore *so1 = wm_store_new_in(other, NULL), *so2 = wm_store_new_in(other, NULL);
    WmStore *so3 = wm_store_new_in(other, NULL), *so4 = wm_store_new_in(other, NULL);
    WmInstance* foreign = NULL;
    void *pd1, *po1, *po2, *pd3 = NULL, *po3 = NULL, *po4 = NULL, *missing = NULL;
    uint8_t* changed = (uint8_t*)malloc(g_library.size + sizeof(custom));
    uint32_t reads;
    int ok = 0;

    memset(&g_fs, 0, sizeof(g_fs));
    g_fs.files[0] = (TestFile){"lib/library.so", g_library.bytes, g_library.size, 0U};
    with_card();
    os_dylink_set_directory("/sd/lib");
    check(!wm_module_load(&program, NULL, app->bytes, app->size) &&
              !wm_module_load_in(other, &other_program, app->bytes, app->size),
          "two engines: the program shared in each");
    reads = g_fs.whole_reads;
    pd1 = build_in(sd1, program);
    po1 = build_in(so1, other_program);
    po2 = build_in(so2, other_program);
    lib_default = library_of(pd1);
    lib_other = library_of(po1);
    check(pd1 && po1 && po2 && g_fs.whole_reads == reads + 1U,
          "a process of each engine linked with the card's library: its file read once, one image");
    check(lib_default && lib_other && lib_default != lib_other && library_of(po2) == lib_other &&
              wm_module_engine(lib_default) == wm_store_engine(NULL) && wm_module_engine(lib_other) == other,
          "each engine has a module of its own, two stores of one engine share theirs");
    check(lib_other && wm_instance_new(&foreign, sd2, lib_other, NULL, NULL, NULL) != 0 && foreign == NULL,
          "a store of the default engine refuses the other engine's library module");
    {
        WmRuntime* runtime = wm_runtime_new(so1, 64u * 1024u, 1024u);
        check(po1 && runtime && dylink_start((Dylink*)po1, runtime) == 0 && call(runtime, dylink_instance((Dylink*)po1),
                                                                       "app_counter", 0, &ok) == 2 && ok,
              "the other engine's process runs with its library");
    }

    /* Freed in any order: the image stays while a module of either engine reads it. */
    drop(&pd1, &sd1);
    pd3 = build_in(sd3, program);
    check(pd3 && library_of(pd3) != lib_other && g_fs.whole_reads == reads + 1U,
          "the default engine's module went with its process; a new one reads the image the other engine keeps");

    /* The file replaced: new processes read the new contents, running ones keep the old image. */
    if (changed)
    {
        memcpy(changed, g_library.bytes, g_library.size);
        memcpy(changed + g_library.size, custom, sizeof(custom));
        g_fs.files[0].bytes = changed;
        g_fs.files[0].size = g_library.size + (uint32_t)sizeof(custom);
    }
    po3 = build_in(so3, other_program);
    lib_new = library_of(po3);
    check(changed && po3 && lib_new && lib_other && lib_new != lib_other && g_fs.whole_reads == reads + 2U &&
              library_of(po1) == lib_other && wm_module_instance_count(lib_other) == 2,
          "the file replaced: a new process gets a module of the new image, the running ones keep theirs");
    g_fs.files[0].bytes = g_library.bytes;
    g_fs.files[0].size = g_library.size;
    check(wm_engine_free(other) == -WM_EBUSY && wm_last_reason_in(other) == WM_REASON_ENGINE_IN_USE,
          "the other engine is not freed while its processes and the loader's modules of it live");
    drop(&po1, &so1);
    drop(&po2, &so2);
    drop(&po3, &so3);
    po4 = build_in(so4, other_program);
    check(po4 && g_fs.whole_reads == reads + 2U,
          "the old contents again: their image is still open, read by the default engine's module");
    drop(&po4, &so4);
    drop(&pd3, &sd3);
    so4 = wm_store_new_in(other, NULL);
    po4 = build_in(so4, other_program);
    check(po4 && g_fs.whole_reads == reads + 3U, "the last module of an image gone, the image closed: read again");
    drop(&po4, &so4);

    /* A library not there: the search's reason is the searching engine's. */
    (void)wm_fail(WM_EINVAL, WM_REASON_PART_STAYS);
    os_dylink_set_directory("/sd/none");
    so4 = wm_store_new_in(other, NULL);
    missing = build_in(so4, other_program);
    check(!missing && wm_last_reason_in(other) == DYLINK_REASON_DEPENDENCY_MISSING &&
              wm_last_reason() == WM_REASON_PART_STAYS,
          "a library missing for the other engine: the reason is there, the default engine's untouched");
    drop(&missing, &so4);
    os_dylink_set_directory(NULL);
    wm_store_free(sd2);
    wm_module_free(program);
    wm_module_free(other_program);
    check(wm_engine_free(other) == 0, "its processes gone, the loader keeps nothing of it: the engine is freed");
    os_shutdown();
    free(changed);
}

/* After kernel(): library.so by bytes, a module of it in each engine, kept while a process of that engine uses it. */
static void engines_bytes(const Binary* app)
{
    WmEngine* other = wm_engine_new();
    WmModule* program = NULL;
    WmModule* other_program = NULL;
    WmStore *sd = wm_store_new(NULL), *so1 = wm_store_new_in(other, NULL), *so2 = wm_store_new_in(other, NULL);
    void *pd, *po1, *po2;
    WmModule* lib;
    check(!wm_module_load(&program, NULL, app->bytes, app->size) &&
              !wm_module_load_in(other, &other_program, app->bytes, app->size),
          "by bytes: the program shared in each engine");
    pd = build_in(sd, program);
    po1 = build_in(so1, other_program);
    po2 = build_in(so2, other_program);
    lib = library_of(po1);
    check(pd && po1 && po2 && lib && library_of(po2) == lib && library_of(pd) != lib &&
              wm_module_engine(lib) == other && wm_module_engine(library_of(pd)) == wm_store_engine(NULL),
          "a library added by bytes: a module in each engine, shared by that engine's processes");
    drop(&po1, &so1);
    check(po2 && lib && wm_module_instance_count(lib) == 1, "the other engine's module stays with its second process");
    drop(&po2, &so2);
    drop(&pd, &sd);
    wm_module_free(program);
    wm_module_free(other_program);
    check(wm_engine_free(other) == 0, "an engine made where another was freed: its library modules went with it");
}
#endif

/* After kernel(): library.so is added by bytes, and taken before the directory's file. */
static void bytes_first(const Binary* app)
{
    with_card();
    g_fs.files[0].opens = 0U;
    os_dylink_set_directory("/sd/lib");
    check(run_to_end(task_of(app, "app_counter", "by-bytes")) == 2U && g_fs.files[0].opens == 0U,
          "a library added by bytes is taken before the directory's file of that name");
    os_dylink_set_directory(NULL);
    os_shutdown();
}

/* As the kernel's loader. */
static void kernel(const Binary* app)
{
    OsTaskHandle first, second, saved, again, missing = NULL;
    uint8_t* image = NULL;
    uint32_t size = 0, written = 0;
    int status = 0;

    check(os_init(g_dylink, WM_COUNT(g_dylink)) == 0, "the kernel, and the loader joins it");
    os_processes_add();
    check(os_dylink_add_library("library.so", g_library.bytes, g_library.size) == 0 &&
              os_dylink_add_library("library.so", g_library.bytes, g_library.size) == 0 &&
              os_dylink_add_library("library.so", g_library.bytes, g_library.size - 1U) == -WM_EINUSE &&
              os_dylink_add_library("", g_library.bytes, g_library.size) == -WM_EINVAL,
          "a library by its name; the same again is the one kept, the name for other bytes refused");
    g_second_by_bytes = shared_module(app, "added by bytes");

    first = task_of(app, "app_counter", "linked-a");
    second = task_of(app, "app_counter", "linked-b");
    check(first && second, "two tasks of the program");
    for (uint32_t i = 0; status == 0 && i < 4000U && first && second &&
                         (os_task_get_state(first) != OS_TASK_DEAD || os_task_get_state(second) != OS_TASK_DEAD);
         ++i)
        status = os_schedule();
    check(first && second && os_task_get_run_count(first) > 1U && os_task_get_run_count(second) > 1U,
          "fuel switches between the two linked tasks");
    {
        OsValue a = {0}, b = {0};
        check(first && second && os_task_get_return_value(first, &a) == 0 &&
                  os_task_get_return_value(second, &b) == 0 && a.value.i32 == 2U && b.value.i32 == 2U,
              "each has the library's data of its own");
    }
    check(run_to_end(task_of(app, "app_counter", "linked-c")) == 2U, "a later one starts with fresh library data");

    /* Saved in the middle of its work, with the library's counter at 1, and read into another task. */
    saved = task_of(app, "app_saved", "saved");
    check(saved && os_schedule() == 0 && os_task_get_state(saved) == OS_TASK_READY,
          "a linked task stopped by fuel in its work");
    check(saved && os_task_swap_out(saved) == -WM_EUNSUPPORTED, "it does not swap out yet");
    check(saved && os_task_get_snapshot_size(saved, &size) == 0 && size > 0U &&
              (image = (uint8_t*)malloc(size)) != NULL &&
              os_task_save_snapshot(saved, image, size, &written) == 0 && written == size,
          "saved: the program's instance and the library's, one memory, one table");
    if (saved)
        os_task_delete(saved);
    again = task_of(app, "app_saved", "again");
    check(again && image && os_task_load_snapshot(again, image, written) == 0,
          "read into a new task its loader built the same way");
    {
        OsTaskHandle fresh = task_of(app, "app_saved", "fresh");
        uint32_t whole = run_to_end(fresh);
        uint32_t result = again ? run_to_end(again) : 0U;
        /* From the middle: fewer slices than a whole run. With the library's memory not read back, 1. */
        check(fresh && again && whole == 2U && result == 2U &&
                  os_task_get_run_count(again) < os_task_get_run_count(fresh),
              "it goes on from the middle, with the library's counter it was saved with");
    }
    free(image);

    {
        /* Processes of one program share its parsed module (kernel decision 9), linked or not. */
        OsTaskHandle a = NULL, b = NULL;
        check(os_task_spawn(&a, app->bytes, app->size, NULL, 0, 0, 0) == 0 &&
                  os_task_spawn(&b, app->bytes, app->size, NULL, 0, 0, 0) == 0 && os_get_program_count() == 1U,
              "two processes of the linked program, one program loaded");
        for (uint32_t i = 0; a && b && i < 4000U &&
                             (os_task_get_state(a) != OS_TASK_DEAD || os_task_get_state(b) != OS_TASK_DEAD);
             ++i)
            os_schedule();
        check(a && b && os_task_get_exit_reason(a) == OS_TASK_EXIT_RETURNED &&
                  os_task_get_exit_reason(b) == OS_TASK_EXIT_RETURNED,
              "both run to their end, each with its own library");
    }
    {
        OsTaskHandle cancelled = task_of(app, "app_work_only", "cancelled");
        check(cancelled && os_schedule() == 0 && os_task_delete(cancelled) == 0,
              "a linked task deleted in the middle of a slice");
    }
    os_shutdown();

    /* Deep sleep: the whole system saved with a linked task in the middle of its work, RAM lost, restored. */
    {
        Stream stream = {NULL, 0, 0};
        OsTaskHandle sleeper;
        uint32_t id = 0;
        g_app = app;
        os_init(g_kernel, WM_COUNT(g_kernel));
        os_processes_add();
        os_dylink_add();
        sleeper = task_of(app, "app_saved", "sleeper");
        if (sleeper)
            id = os_task_get_id(sleeper);
        check(sleeper && os_schedule() == 0 && os_system_save(stream_write, &stream) == 0,
              "the whole system saved with a linked task in its work");
        os_shutdown();
        os_init(g_kernel, WM_COUNT(g_kernel));
        os_processes_add();
        check(os_dylink_add() == 0 &&
                  os_system_restore(stream_read, &stream, find_module, NULL, 0U) == 0,
              "after the sleep: the kernel, its loader, and the system restored");
        check(run_to_end(os_task_find_by_id(id)) == 2U, "the linked task goes on to its end");
        os_shutdown();
        free(stream.bytes);
    }

    /* Swap: a linked task in the middle of the library's work leaves RAM whole, its frames to the store, and comes back. */
    {
        static const OsPageStore store = {&os_page_store, 0U, &slot_io, SLOTS, 8U, NULL};
        OsPageStats stats;
        OsTaskHandle fresh, swapped;
        uint32_t whole, result;
        size_t parsed;
        os_init(g_kernel, WM_COUNT(g_kernel));
        os_processes_add();
        os_dylink_add();
        check(os_page_store_set(&store) == 0, "a page store of 128 frames, 8 of them in RAM");
        fresh = task_of(app, "app_saved", "fresh");
        whole = run_to_end(fresh);
        {
            /* What a task costs while no process holds the library's module. */
            OsTaskHandle probe = NULL;
            parsed = task_cost(app, "before", &probe);
            if (probe)
                os_task_delete(probe);
        }
        swapped = task_of(app, "app_saved", "swapped");
        check(swapped && os_schedule() == 0 && os_task_get_state(swapped) == OS_TASK_READY &&
                  os_task_swap_out(swapped) == 0 && os_task_is_swapped(swapped),
              "a linked task stopped inside the library swapped out: its state and frames to the store");
        (void)os_page_get_stats(&stats);
        check(stats.stores > 0U, "its frames were written to the store");
        {
            /* Swapped out, its process is freed: it holds no module of the library (decision 2). */
            OsTaskHandle probe = NULL;
            size_t after = task_cost(app, "after", &probe);
            check(probe && after == parsed, "the swapped-out task holds no module: the next task parses it as the first did");
            if (probe)
                os_task_delete(probe);
        }
        result = swapped ? run_to_end(swapped) : 0U;
        check(whole == 2U && result == 2U && !os_task_is_swapped(swapped) &&
                  os_task_get_run_count(swapped) == os_task_get_run_count(fresh),
              "back on its kept memory, it ends as a run that never left: the same count, the same slices");
        {
            /* Decision 3: the memory is the task's store's, whichever made it. */
            OsTaskHandle imported = task_of(&g_import, "app_saved", "imported");
            check(imported && os_schedule() == 0 && os_task_get_state(imported) == OS_TASK_READY &&
                      os_task_swap_out(imported) == 0 && os_task_is_swapped(imported),
                  "a program importing its memory, which the loader made, swapped out in the library's work");
            check(imported && run_to_end(imported) == 2U && !os_task_is_swapped(imported),
                  "back on the memory its store kept, it ends with the library's count it had (2)");
            if (imported)
                os_task_delete(imported);
        }

        /* Swapped out, then the whole system saved for a deep sleep and restored. */
        {
            Stream stream = {NULL, 0, 0};
            OsTaskHandle sleeper = task_of(app, "app_saved", "sleeper");
            uint32_t id = sleeper ? os_task_get_id(sleeper) : 0U;
            g_app = app;
            check(sleeper && os_schedule() == 0 && os_task_swap_out(sleeper) == 0 &&
                      os_system_save(stream_write, &stream) == 0,
                  "a swapped-out linked task, and the whole system saved");
            os_shutdown();
            os_init(g_kernel, WM_COUNT(g_kernel));
            os_processes_add();
            os_dylink_add();
            os_page_store_set(&store);
            check(os_system_restore(stream_read, &stream, find_module, NULL, 0U) == 0 &&
                      run_to_end(os_task_find_by_id(id)) == 2U,
                  "restored after the sleep, it goes on to its end");
            free(stream.bytes);
        }
        os_shutdown();
    }

    /* Without the loader the program is an ordinary one, and its imports are nothing the kernel has. */
    check(os_init(g_kernel, WM_COUNT(g_kernel)) == 0 &&
              os_task_create(&missing, app->bytes, app->size, "app_counter", "plain", 64U * 1024U,
                             OS_TASK_PRIORITY_NORMAL) != 0 &&
              missing == NULL,
          "without the loader the program does not load");
    os_processes_add();
    os_shutdown();
}

/* Decision 4: where a program says its library is, by its runtime paths or, by our extension, its imports. */
static Binary g_rpath, g_rpath_absolute, g_import_path, g_chain, g_mid, g_dep;

/* A process started by its path, run to its end: 1 when it ended without an error. */
static int spawned(const char* path)
{
    OsTaskHandle task = NULL;
    int status = 0;
    if (os_task_spawn_path(&task, path, NULL, 0, 0, 0) != 0)
        return 0;
    for (uint32_t i = 0; status == 0 && i < 4000U && os_task_get_state(task) != OS_TASK_DEAD; ++i)
        status = os_schedule();
    return os_task_get_state(task) == OS_TASK_DEAD && os_task_get_exit_code(task) == 0U;
}

/* A native function under the module a program names a library by: the host is asked first, as for any import. */
static OS_HOST_FUNCTION(native_increment)
{
    OS_HOST_RETURNS(uint32_t);
    (void)runtime;
    (void)os_host_user;
    (void)os_host_memory;
    OS_HOST_RETURN(40U);
}

static const WmHostImport g_native[] = {{"library_increment", "i()", native_increment}};
static const WmHostImports g_native_imports = {&wm_host_imports, "lib/library.so", g_native, WM_COUNT(g_native), NULL};

static void paths(void)
{
    TestFile* shared = &g_fs.files[0];
    TestFile* beside = &g_fs.files[2];
    TestFile* absolute = &g_fs.files[4];
    TestFile* imported = &g_fs.files[6];
    OsTaskHandle task = NULL;
    memset(&g_fs, 0, sizeof(g_fs));
    g_fs.files[0] = (TestFile){"lib/library.so", g_library.bytes, g_library.size, 0U};
    g_fs.files[1] = (TestFile){"apps/game/game.wasm", g_rpath.bytes, g_rpath.size, 0U};
    g_fs.files[2] = (TestFile){"apps/game/lib/library.so", g_library.bytes, g_library.size, 0U};
    g_fs.files[3] = (TestFile){"apps/abs.wasm", g_rpath_absolute.bytes, g_rpath_absolute.size, 0U};
    g_fs.files[4] = (TestFile){"x/library.so", g_library.bytes, g_library.size, 0U};
    g_fs.files[5] = (TestFile){"apps/imp/imp.wasm", g_import_path.bytes, g_import_path.size, 0U};
    g_fs.files[6] = (TestFile){"apps/imp/lib/library.so", g_library.bytes, g_library.size, 0U};
    g_fs.files[7] = (TestFile){"apps/chain/chain.wasm", g_chain.bytes, g_chain.size, 0U};
    g_fs.files[8] = (TestFile){"apps/chain/lib/mid.so", g_mid.bytes, g_mid.size, 0U};
    g_fs.files[9] = (TestFile){"apps/chain/lib/dep.so", g_dep.bytes, g_dep.size, 0U};
    with_card();
    os_dylink_set_directory("/sd/lib");

    check(spawned("/sd/apps/game/game.wasm") && beside->opens == 1U && shared->opens == 0U,
          "paths: the runtime path $ORIGIN/lib, from the program's directory");
    check(spawned("/sd/apps/abs.wasm") && absolute->opens == 1U && shared->opens == 0U,
          "paths: an absolute runtime path, that directory");
    check(spawned("/sd/apps/chain/chain.wasm") && g_fs.files[8].opens == 1U && g_fs.files[9].opens == 1U,
          "paths: a library's own runtime path $ORIGIN is its directory: mid.so finds dep.so beside it");
    check(!spawned("/sd/apps/imp/imp.wasm") && imported->opens == 0U,
          "paths: an import's module that is a path means nothing until the extension is added");
    wm_part_attach(&dylink_import_paths);
    check(spawned("/sd/apps/imp/imp.wasm") && imported->opens == 1U && shared->opens == 0U,
          "paths: with the extension, the import's module lib/library.so, from the program's directory");
    beside->name = NULL;
    absolute->name = NULL;
    imported->name = NULL;
    check(spawned("/sd/apps/game/game.wasm") && spawned("/sd/apps/abs.wasm") && spawned("/sd/apps/imp/imp.wasm") &&
              shared->opens == 3U,
          "paths: no file where they say: found by the file's name in the library directory");
    check(os_task_create(&task, g_rpath.bytes, g_rpath.size, "app_main", "bytes", 64U * 1024U,
                         OS_TASK_PRIORITY_NORMAL) == 0 &&
              run_to_end(task) == 2U && shared->opens == 4U,
          "paths: a program given as bytes has no $ORIGIN: found by the name");
    {
        /* Back from swap the task is built again with its path: the same file. */
        static const OsPageStore store = {&os_page_store, 0U, &slot_io, SLOTS, 8U, NULL};
        beside->name = "apps/game/lib/library.so";
        check(os_page_store_set(&store) == 0 &&
                  os_task_spawn_path(&task, "/sd/apps/game/game.wasm", NULL, 0, 0, 0) == 0 &&
                  os_task_swap_out(task) == 0 && os_task_swap_in(task) == 0 &&
                  beside->opens == 3U,
              "paths: swapped out and back, its library is opened again where its runtime path says");
        os_task_delete(task);
    }
    os_dylink_set_directory(NULL);
    check(spawned("/sd/apps/game/game.wasm") && beside->opens == 4U,
          "paths: with no library directory, runtime paths still find files");
    beside->name = NULL;
    check(!spawned("/sd/apps/game/game.wasm"), "paths: with no file and no directory, the program does not load");
    {
        /* A native function of that module's name is the host's: the library is not even opened. */
        uint32_t opens = shared->opens + imported->opens;
        check(wm_part_attach(&g_native_imports.part) == 0 &&
                  os_task_create(&task, g_import_path.bytes, g_import_path.size, "app_main", "native", 64U * 1024U,
                                 OS_TASK_PRIORITY_NORMAL) == 0 &&
                  run_to_end(task) == 40U && shared->opens + imported->opens == opens,
              "paths: the host's native function of that module's name is taken before the library");
        os_task_delete(task);
    }
    os_shutdown();
}

/* A RAM code store: a library's module gets its image as a program's does (wasm-rtos-vm decision 31). */
static uint32_t g_code[64U * 1024U / 4U];

static int code_write(void* context, uint32_t offset, const void* data, uint32_t size)
{
    (void)context;
    memcpy((uint8_t*)g_code + offset, data, size);
    return 0;
}

/* Whether this interpreter predecodes, so has records to image: not where UBSan makes it too large. */
static int predecodes(void)
{
    /* (module (func)) */
    static const uint8_t lone[] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
                                   0x03, 0x02, 0x01, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
    WmStore* store = wm_store_new(NULL);
    WmRuntime* runtime = wm_runtime_new(store, 4096U, 16U);
    WmModule* module = NULL;
    WmInstance* instance = NULL;
    int yes = !wm_module_load(&module, NULL, lone, sizeof(lone)) &&
              !wm_instance_new(&instance, store, module, runtime, NULL, NULL) && !wm_module_predecoded(module);
    wm_instance_free(instance);
    wm_module_free(module);
    wm_runtime_free(runtime);
    wm_store_free(store);
    return yes;
}

/*
 * The host's settings of the loader as parts: a kernel started again with
 * the same list keeps its library, the name for other bytes and a library
 * of nothing are refused with their own reasons; another engine refuses
 * them all, and a loader before os_init is refused without starting one.
 */
static void host_parts(const Binary* app)
{
    const OsDylinkLibrary library = {&os_dylink_library, "library.so", g_library.bytes, g_library.size};
    const OsDylinkLibrary other = {&os_dylink_library, "library.so", g_library.bytes, g_library.size - 1U};
    const OsDylinkLibrary empty = {&os_dylink_library, "", g_library.bytes, g_library.size};
    const OsDylinkDirectory card = {&os_dylink_directory, "/card/lib"};
    const DylinkProviders none = {&dylink_providers, NULL, 0U};
    const WmPart* const parts[] = {&os_all_objects, &os_dylink_loader.part, &library.part};

    check(os_init(parts, WM_COUNT(parts)) == 0 && run_to_end(task_of(app, "app_counter", "restart-a")) == 2U,
          "a kernel with its library listed");
    os_shutdown();
    check(os_init(parts, WM_COUNT(parts)) == 0 && run_to_end(task_of(app, "app_counter", "restart-b")) == 2U,
          "started again with the same list: the library kept is the one listed");
    check(wm_part_attach(&other.part) == -WM_EINVAL && wm_last_reason() == DYLINK_REASON_LIBRARY_TWICE &&
              wm_part_failed() == &other.part,
          "the name for other bytes refused, as a name given twice");
    check(wm_part_attach(&empty.part) == -WM_EINVAL && wm_last_reason() == DYLINK_REASON_LIBRARY_EMPTY,
          "a library of no name refused as one");
#if WM_STORE_BYTES
    {
        WmEngine* engine = wm_engine_new();
        check(engine && wm_part_attach_in(engine, &card.part) == -WM_EUNSUPPORTED &&
                  wm_last_reason_in(engine) == WM_REASON_PART_DEFAULT_ENGINE_ONLY &&
                  wm_part_failed_in(engine) == &card.part && wm_part_attach_in(engine, &library.part) == -WM_EUNSUPPORTED &&
                  wm_part_attach_in(engine, &os_dylink_loader.part) == -WM_EUNSUPPORTED &&
                  wm_part_attach_in(engine, &none.part) == -WM_EUNSUPPORTED &&
                  wm_last_reason_in(engine) == WM_REASON_PART_DEFAULT_ENGINE_ONLY && wm_last_reason() != WM_REASON_PART_DEFAULT_ENGINE_ONLY,
              "another engine refuses the loader and its settings: the host's, for every engine");
        check(engine && wm_engine_free(engine) == 0, "and is freed with none of them");
    }
#else
    (void)card, (void)none;
#endif
    os_shutdown();
    check(wm_part_attach(&os_dylink_loader.part) == -WM_EINVAL && wm_last_reason() == OS_REASON_NOT_STARTED &&
              !g_os.initialized,
          "a loader before os_init refused, the kernel not started from inside its attach");
}

static void code_images(const Binary* app)
{
    OsCodeStore store = {&os_code_store, 0U, NULL, (const uint8_t*)g_code, sizeof(g_code), 0U, NULL, code_write};
    OsCodeStoreStats stats = {0};
    OsTaskHandle task;
    if (!predecodes())
    {
        printf("SKIP code images: the interpreter runs in place (as with UBSan)\n");
        return;
    }
    memset(g_code, 0, sizeof(g_code));
    /* library.so stays added by bytes from before: the loader's libraries outlive os_shutdown. */
    check(os_init(g_dylink, WM_COUNT(g_dylink)) == 0 && os_code_store_add(&store, 1U) == 0,
          "code images: the kernel, the loader and a store");
    /* Written while the task is there: its modules go with its end. */
    task = task_of(app, "app_counter", "imaged");
    check(task && os_schedule() == 0 && os_task_get_state(task) != OS_TASK_DEAD, "code images: a linked task runs");
    for (int i = 0; i < 4 && os_code_store_write_pending() == 0; ++i)
        ;
    check(os_code_store_get_stats(&store, &stats) == 0 && stats.images == 2U && stats.mapped == 2U,
          "code images: the program's and the library's are written and mapped");
    check(run_to_end(task) == 2U, "code images: it goes on from them to its end");
    check(run_to_end(task_of(app, "app_counter", "mapped")) == 2U && os_code_store_get_stats(&store, &stats) == 0 &&
              stats.images == 2U && stats.mapped == 4U && os_code_store_write_pending() == -WM_EEMPTY,
          "code images: a later task maps both, nothing more to write");
    os_shutdown();
}

/* Decision 5: a library gives what programs import from a module. */
static Binary g_console, g_provider_app;
static uint32_t g_out_sum, g_out_calls;

/* What the provider hands down: the sum of the text it read in the program's memory. */
static OS_HOST_FUNCTION(test_out)
{
    OS_HOST_ARG(uint32_t, sum);
    (void)runtime;
    (void)os_host_user;
    (void)os_host_memory;
    g_out_sum += sum;
    ++g_out_calls;
    return 0;
}

static const WmHostImport g_test[] = {{"out", "v(i)", test_out}};
static const WmHostImports g_test_imports = {&wm_host_imports, "test", g_test, WM_COUNT(g_test), NULL};

/* ... and a native console_write: the host's, taken before the provider's library. */
static OS_HOST_FUNCTION(native_write)
{
    OS_HOST_RETURNS(uint32_t);
    (void)runtime;
    (void)os_host_user;
    (void)os_host_memory;
    OS_HOST_RETURN(40U);
}

static const WmHostImport g_console_native[] = {{"console_write", "i(ii)", native_write}};
static const WmHostImports g_console_imports = {&wm_host_imports, "console", g_console_native, WM_COUNT(g_console_native), NULL};

static void providers(void)
{
    static const DylinkProvider console_list[] = {{"console", "console.so"}};
    static const DylinkProvider absent_list[] = {{"console", "absent.so"}};
    static const DylinkProviders console = {&dylink_providers, console_list, 1U};
    static const DylinkProviders absent = {&dylink_providers, absent_list, 1U};
    OsTaskHandle a, b, task = NULL;
    check(os_init(g_dylink, WM_COUNT(g_dylink)) == 0 && wm_part_attach(&g_test_imports.part) == 0 &&
              os_dylink_add_library("console.so", g_console.bytes, g_console.size) == 0,
          "providers: the kernel, the loader, the host's test table and console.so by bytes");
    check(os_task_create(&task, g_provider_app.bytes, g_provider_app.size, "app_main", "none", 64U * 1024U,
                         OS_TASK_PRIORITY_NORMAL) != 0,
          "providers: an import from a module no one gives does not link");
    wm_part_attach(&console.part);
    a = task_of(&g_provider_app, "app_main", "provided-a");
    b = task_of(&g_provider_app, "app_main", "provided-b");
    check(run_to_end(a) == 2U && run_to_end(b) == 2U,
          "providers: two programs link the module's library, each its own instance (its own count)");
    check(g_out_calls == 4U && g_out_sum == 2U * ('h' + 'i' + 'a' + 'b' + 'c'),
          "providers: the library reads each program's text in its memory, its own imports the host's");
    wm_part_detach(&console.part);
    wm_part_attach(&absent.part);
    check(os_task_create(&task, g_provider_app.bytes, g_provider_app.size, "app_main", "absent", 64U * 1024U,
                         OS_TASK_PRIORITY_NORMAL) != 0,
          "providers: a provider whose library is not there does not link");
    /* Its library still not there: with the host's function it is not even looked for. */
    check(wm_part_attach(&g_console_imports.part) == 0 && run_to_end(task_of(&g_provider_app, "app_main", "native")) == 40U,
          "providers: the host's native function of the module is taken before the library");
    wm_part_detach(&absent.part);
    os_shutdown();
}

/* What a C library linked as a shared library asks of the loader (runtime.c), and the WASI SDK's own libc.so. */
static Binary g_runtime, g_runtime_app, g_libc_app;
static char g_output[256];
static uint32_t g_output_size;

static void output_write(void* context, uint32_t task_id, uint32_t fd, const void* data, uint32_t size)
{
    (void)context, (void)task_id, (void)fd;
    if (size > sizeof(g_output) - 1U - g_output_size)
        size = (uint32_t)sizeof(g_output) - 1U - g_output_size;
    memcpy(g_output + g_output_size, data, size);
    g_output_size += size;
}

/* The task's exit code once it ends, or 0xFFFFFFFF when it does not. */
static uint32_t exit_code(OsTaskHandle task)
{
    int status = 0;
    for (uint32_t i = 0; status == 0 && i < 100000U && task && os_task_get_state(task) != OS_TASK_DEAD; ++i)
        status = os_schedule();
    return task && os_task_get_state(task) == OS_TASK_DEAD ? os_task_get_exit_code(task) : 0xFFFFFFFFU;
}

static void libraries_of_c(void)
{
    static const OsOutputPort port = {&os_output_port, NULL, output_write};
    const char* sysroot = getenv("WASI_SYSROOT");
    char path[512];
    Binary libc = {NULL, 0};
    OsTaskHandle task = NULL;
    check(os_init(g_dylink, WM_COUNT(g_dylink)) == 0 &&
              os_dylink_add_library("runtime.so", g_runtime.bytes, g_runtime.size) == 0,
          "C libraries: the kernel, the loader, runtime.so by bytes");
    check(os_task_create(&task, g_runtime_app.bytes, g_runtime_app.size, "app_main", "no-wasi", 64U * 1024U,
                         OS_TASK_PRIORITY_NORMAL) != 0,
          "C libraries: without WASI added, a library's WASI import is missing");
    check(wm_part_attach(&os_wasi.part) == 0 && run_to_end(task_of(&g_runtime_app, "app_main", "runtime")) == 64U,
          "C libraries: a library's WASI call the kernel lacks answers ENOSYS of its import's type, its second data "
          "segment is where an extended constant expression puts it, the heap's start comes through GOT.mem");
    snprintf(path, sizeof(path), "%s/lib/wasm32-wasip1/libc.so", sysroot ? sysroot : "/opt/homebrew/share/wasi-sysroot");
    if (!g_libc_app.bytes || !load(path, &libc))
    {
        /* Where WASI_SYSROOT says there is one (as in CI), its absence is a failure, not a skip. */
        if (sysroot)
            check(0, "C libraries: libc.so where WASI_SYSROOT says");
        printf("SKIP the WASI SDK's libc.so: no test/program_libc.wasm, or no %s (WASI_SYSROOT)\n", path);
    }
    else
    {
        g_output_size = 0;
        check(os_output_port_set(&port) == 0 &&
                  os_dylink_add_library("libc.so", libc.bytes, libc.size) == 0 &&
                  os_task_create(&task, g_libc_app.bytes, g_libc_app.size, "_start", "libc", 64U * 1024U,
                                 OS_TASK_PRIORITY_NORMAL) == 0 &&
                  exit_code(task) == 7U && g_output_size == 19U && !memcmp(g_output, "hello from libc.so\n", 19U),
              "C libraries: a program built with -fPIC -Wl,-pie and the WASI SDK's libc.so runs: printf, malloc, "
              "fopen answering ENOSYS, its exit code");
    }
    os_shutdown();
    free(libc.bytes);
}

/* The counting allocator first, before anything is made; the fast loop stays for every test. */
static const WmAllocatorPart g_counted = {&wm_allocator, counted};
static const WmPart* const g_engine[] = {&g_counted.part, &wm_fast};

/* ---- Builds that fail before an instance (decision 9): what they found goes, the cache stays clean ---- */

static WmModule* g_nested_chain;
static int g_nested_ok;
/* What the nested build does: fail (dep.so hidden) or link and be freed at once. */
static int g_nested_fails;

static void nested_build(void)
{
    WmStore* store = wm_store_new(NULL);
    void* process;
    g_hide_dep = g_nested_fails;
    process = build_in(store, g_nested_chain);
    g_hide_dep = 0;
    g_nested_ok = g_nested_fails ? process == NULL : process != NULL;
    drop(&process, &store);
}

/* program_chain needs mid.so, which needs dep.so: with dep.so missing, mid.so is found and nothing is made. */
static void failed_builds(void)
{
    static const uint8_t custom[5] = {0x00, 0x03, 0x01, 'x', 0x00};
    uint8_t* versions[10] = {NULL};
    WmModule* chain = NULL;
    WmStore* store;
    void* process;
    size_t base;
    uint32_t reads;
    int all = 1;

    memset(&g_fs, 0, sizeof(g_fs));
    g_fs.files[0] = (TestFile){"lib/mid.so", g_mid.bytes, g_mid.size, 0U};
    with_card();
    os_dylink_set_directory("/sd/lib");
    check(!wm_module_load(&chain, NULL, g_chain.bytes, g_chain.size), "a program whose library needs another");
    /* Linked once first: what the program keeps once instantiated (its predecoded code) is not counted below. */
    g_fs.files[1] = (TestFile){"lib/dep.so", g_dep.bytes, g_dep.size, 0U};
    store = wm_store_new(NULL);
    process = build_in(store, chain);
    check(process != NULL, "with dep.so there, it links");
    drop(&process, &store);
    g_fs.files[1] = (TestFile){NULL, NULL, 0U, 0U};
    wm_code_cache_trim(0U);
    base = g_live;
    reads = g_fs.whole_reads;

    /* Files: each attempt a new version of mid.so; every image goes with its failed build. */
    for (uint32_t i = 0; i < 10U; ++i)
    {
        if (!(versions[i] = (uint8_t*)malloc(g_mid.size + sizeof(custom))))
            break;
        memcpy(versions[i], g_mid.bytes, g_mid.size);
        memcpy(versions[i] + g_mid.size, custom, sizeof(custom));
        versions[i][g_mid.size + sizeof(custom) - 1U] = (uint8_t)i;
        g_fs.files[0].bytes = versions[i];
        g_fs.files[0].size = g_mid.size + (uint32_t)sizeof(custom);
        store = wm_store_new(NULL);
        process = build_in(store, chain);
        all &= process == NULL && wm_last_reason() == DYLINK_REASON_DEPENDENCY_MISSING &&
               g_fs.whole_reads == reads + i + 1U;
        drop(&process, &store);
        wm_code_cache_trim(0U);
        all &= g_live == base;
    }
    check(all && versions[9], "ten builds failing after mid.so was found, each file new: all fail for dep.so, "
                              "nothing left, no slot of the cache kept");
    g_fs.files[0].bytes = g_mid.bytes;
    g_fs.files[0].size = g_mid.size;
    g_fs.files[1] = (TestFile){"lib/dep.so", g_dep.bytes, g_dep.size, 0U};
    store = wm_store_new(NULL);
    process = build_in(store, chain);
    check(process != NULL, "dep.so there: the same build links");
    drop(&process, &store);
    wm_code_cache_trim(0U);
    check(g_live == base, "freed, its libraries' modules and images went");

    /* A build nested in another's search fails after finding the outer's mid.so: the outer still links it. */
    g_nested_chain = chain;
    g_nested_fails = 1;
    g_dep_stat_hook = nested_build;
    store = wm_store_new(NULL);
    process = build_in(store, chain);
    check(g_nested_ok && process != NULL && wm_module_instance_count(chain) == 1,
          "a nested build that fails leaves the outer build the module it found");
    drop(&process, &store);
    /* ... and one that links and is freed before the outer has made an instance. */
    g_nested_fails = 0;
    g_dep_stat_hook = nested_build;
    store = wm_store_new(NULL);
    process = build_in(store, chain);
    check(g_nested_ok && process != NULL, "a nested build freed before the outer links: the module waits for it");
    {
        WmRuntime* runtime = process ? wm_runtime_new(store, 64u * 1024u, 1024u) : NULL;
        uint32_t value = 0;
        check(runtime && dylink_start((Dylink*)process, runtime) == 0 &&
                  wm_call(runtime, function(dylink_instance((Dylink*)process), "app_main"), NULL, &value) == 0,
              "the outer process runs through both libraries");
    }
    drop(&process, &store);
    wm_code_cache_trim(0U);
    check(g_live == base, "nested builds leave nothing");

    /* By bytes: mid.so added, dep.so not; then added, and the same build links. */
    os_dylink_set_directory(NULL);
    os_dylink_add_library("mid.so", g_mid.bytes, g_mid.size);
    all = 1;
    for (int i = 0; i < 3; ++i)
    {
        store = wm_store_new(NULL);
        process = build_in(store, chain);
        all &= process == NULL && wm_last_reason() == DYLINK_REASON_DEPENDENCY_MISSING;
        drop(&process, &store);
        wm_code_cache_trim(0U);
        all &= g_live == base;
    }
    check(all, "by bytes: three builds failing for dep.so leave no module of mid.so");
#if WM_STORE_BYTES
    {
        WmEngine* other = wm_engine_new();
        WmModule* other_chain = NULL;
        check(other && !wm_part_attach_in(other, &g_counted_other.part) &&
                  !wm_module_load_in(other, &other_chain, g_chain.bytes, g_chain.size),
              "the program in a second engine, its memory counted");
        size_t other_base = g_live;
        store = wm_store_new_in(other, NULL);
        process = build_in(store, other_chain);
        check(process == NULL && wm_last_reason_in(other) == DYLINK_REASON_DEPENDENCY_MISSING,
              "the second engine's build fails there");
        drop(&process, &store);
        check(g_live == other_base, "nothing of the second engine is left in the cache");
        wm_module_free(other_chain);
        check(wm_engine_free(other) == 0, "the second engine is freed: the cache holds nothing of it");
    }
#endif
    os_dylink_add_library("dep.so", g_dep.bytes, g_dep.size);
    store = wm_store_new(NULL);
    process = build_in(store, chain);
    check(process != NULL, "dep.so added: the same build links");
    drop(&process, &store);
    wm_code_cache_trim(0U);
    check(g_live == base, "freed, nothing left");
    wm_module_free(chain);
    os_shutdown();
    for (uint32_t i = 0; i < 10U; ++i)
        free(versions[i]);
}

#if WM_STORE_BYTES
/* A finder that finds nothing: the missing library is dylink.c's own failure. */
static unsigned g_finds;
static int find_none(void* context, WmStore* store, const char* name, WmModule** out)
{
    (void)context, (void)store, (void)name;
    ++g_finds;
    *out = NULL;
    return 0;
}

/* dylink_build in the program's engine (decision 9): its own store there, its failures there. */
static void engine_builds(const Binary* app)
{
    WmEngine* other = wm_engine_new();
    WmModule *program = NULL, *other_program = NULL;
    Dylink* process = NULL;
    DylinkOptions options = {NULL, find, NULL, NULL, 16u * 1024u, NULL, NULL, NULL};
    WmStore* plain = wm_store_new(NULL);
    size_t base;
    int ok = 0;
    check(other && !wm_part_attach_in(other, &g_counted_other.part) && !wm_module_load(&program, NULL, app->bytes, app->size) &&
              !wm_module_load_in(other, &other_program, app->bytes, app->size),
          "dylink_build: the program in each engine");
    base = g_live;
    check(!dylink_build(&process, other_program, &options) && dylink_instance(process) &&
              wm_store_engine(dylink_instance(process)->owned.store) == other,
          "without a store given, the process's own is made in its program's engine");
    if (dylink_instance(process))
    {
        WmRuntime* runtime = wm_runtime_new(dylink_instance(process)->owned.store, 64u * 1024u, 1024u);
        check(runtime && dylink_start(process, runtime) == 0 &&
                  call(runtime, dylink_instance(process), "app_counter", 0, &ok) == 2 && ok,
              "it runs in the second engine");
    }
    dylink_free(process);
    process = NULL;
    check(g_live == base, "freed with its store");

    (void)wm_fail(WM_EINVAL, WM_REASON_PART_STAYS);
    options.find = find_none;
    check(dylink_build(&process, other_program, &options) == -WM_EUNLINKABLE &&
              wm_last_reason_in(other) == DYLINK_REASON_DEPENDENCY_MISSING && wm_last_reason() == WM_REASON_PART_STAYS,
          "a library missing for the second engine's process: the reason there, the default engine's kept");
    dylink_free(process);
    process = NULL;
    check(dylink_build(&process, program, &options) == -WM_EUNLINKABLE &&
              wm_last_reason() == DYLINK_REASON_DEPENDENCY_MISSING &&
              wm_last_reason_in(other) == DYLINK_REASON_DEPENDENCY_MISSING,
          "the same in the default engine: wm_last_reason() as before");
    dylink_free(process);
    process = NULL;

    (void)wm_fail(WM_EINVAL, WM_REASON_PART_STAYS);
    g_finds = 0;
    options.store = plain;
    check(dylink_build(&process, other_program, &options) == -WM_EUNSUPPORTED && !process && g_finds == 0 &&
              wm_last_reason() == DYLINK_REASON_STORE_OF_OTHER_ENGINE &&
              wm_last_reason_in(other) == DYLINK_REASON_DEPENDENCY_MISSING,
          "a store of another engine refused before any search, its reason in the store's engine");
    options.store = NULL;
    {
        void* loaded = build_in(plain, other_program);
        check(!loaded && g_live == base, "through the kernel's loader too: nothing found, nothing cached");
    }
    check(g_live == base, "nothing of either engine left");
    wm_store_free(plain);
    wm_module_free(program);
    wm_module_free(other_program);
    check(wm_engine_free(other) == 0, "the second engine freed");
}
#endif

int main(void)
{
    Binary app;
    if (wm_parts_attach(g_engine, WM_COUNT(g_engine)) != 0)
        return 1;
    if (!load("test/program.wasm", &app) || !load("test/library.so", &g_library) ||
        !load("test/program_import.wasm", &g_import) || !load("test/program_rpath.wasm", &g_rpath) ||
        !load("test/program_rpath_absolute.wasm", &g_rpath_absolute) || !load("test/program_import_path.wasm", &g_import_path) ||
        !load("test/program_chain.wasm", &g_chain) || !load("test/mid.so", &g_mid) || !load("test/dep.so", &g_dep) ||
        !load("test/console.so", &g_console) || !load("test/program_provider.wasm", &g_provider_app) ||
        !load("test/runtime.so", &g_runtime) || !load("test/program_runtime.wasm", &g_runtime_app))
    {
        printf("FAIL the test's program and library (test/build.sh)\n");
        return 1;
    }
    alone(&app);
    directory(&app);
#if WM_STORE_BYTES
    engines_files(&app);
#endif
    /* Before kernel() adds library.so by bytes: the search's last place is then the library directory. */
    paths();
    kernel(&app);
    host_parts(&app);
#if WM_STORE_BYTES
    engines_bytes(&app);
#endif
    bytes_first(&app);
    code_images(&app);
    providers();
    /* program_libc.wasm is built only where the WASI SDK is. */
    (void)load("test/program_libc.wasm", &g_libc_app);
    libraries_of_c();
    failed_builds();
#if WM_STORE_BYTES
    engine_builds(&app);
#endif
    check(g_second_by_bytes > 0U && g_second_mapped == g_second_by_bytes && g_second_read == g_second_by_bytes,
          "a second task costs the same with its library by bytes or from a file: neither parses it again");
    free(app.bytes);
    free(g_library.bytes);
    free(g_import.bytes);
    free(g_rpath.bytes);
    free(g_rpath_absolute.bytes);
    free(g_import_path.bytes);
    free(g_chain.bytes);
    free(g_mid.bytes);
    free(g_dep.bytes);
    free(g_console.bytes);
    free(g_provider_app.bytes);
    free(g_runtime.bytes);
    free(g_runtime_app.bytes);
    free(g_libc_app.bytes);
    printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures != 0;
}
