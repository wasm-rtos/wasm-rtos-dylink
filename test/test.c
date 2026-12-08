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

static WmResult state_put(void* context, const void* data, uint32_t size)
{
    (void)context;
    if (g_state.length + size > sizeof(g_state.bytes))
        return "exhaustion: state too large";
    memcpy(g_state.bytes + g_state.length, data, size);
    g_state.length += size;
    return NULL;
}

static WmResult state_get(void* context, void* data, uint32_t size)
{
    (void)context;
    if (g_state.at + size > g_state.length)
        return "malformed: state too short";
    memcpy(data, g_state.bytes + g_state.at, size);
    g_state.at += size;
    return NULL;
}

/* A page store in RAM: slots of one frame each. */
#define SLOTS 128
static uint8_t g_slots[SLOTS][4096];

static OsStatus slot_write(void* context, uint32_t slot, const void* frame)
{
    (void)context;
    memcpy(g_slots[slot], frame, sizeof(g_slots[slot]));
    return OS_STATUS_OK;
}

static OsStatus slot_read(void* context, uint32_t slot, void* frame)
{
    (void)context;
    memcpy(frame, g_slots[slot], sizeof(g_slots[slot]));
    return OS_STATUS_OK;
}

/* A finder that keeps nothing: each process's library is loaded in its store and goes with it. */
static WmResult find(void* context, WmStore* store, const char* name, WmModule** out)
{
    (void)context;
    if (strcmp(name, "library.so"))
        return "unlinkable: no such library";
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
    *ok = f && wm_call(runtime, f, &argument, &value) == NULL;
    return value;
}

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
    WmResult result;
    int ok;

    check(!wm_module_load(&module, NULL, app->bytes, app->size) && dylink_is(module), "the program has dylink.0");
    check(dylink_build(&process, module, &options) == NULL && (instance = dylink_instance(process)) != NULL,
          "built with its library, none of their code run");
    if (!process || !dylink_instance(process))
        return;
    instance = dylink_instance(process);
    check(dylink_start(process, runtime) == NULL && dylink_start(process, runtime) == NULL,
          "started once; again does nothing");
    wm_set_fuel(runtime, 1);
    result = wm_call(runtime, function(instance, "app_main"), &argument, &value);
    for (attempts = 0; attempts < 2000 && result == wm_fuel_exhausted; ++attempts)
    {
        wm_set_fuel(runtime, 1);
        result = wm_resume(runtime, &value);
    }
    check(result == NULL && value == 42, "fuel of one instruction at a time, across a call into the library");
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
        check(dylink_build(&process, module, &options) == NULL && dylink_start(process, runtime) == NULL,
              "a process built again in a store of the host's, for a swap");
        instance = dylink_instance(process);
        wm_set_fuel(runtime, 20000);
        result = wm_call(runtime, function(instance, "app_saved"), NULL, &value);
        check(result == wm_fuel_exhausted && wm_snapshot_write_state(runtime, instance, state_put, NULL) == NULL,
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
        check(dylink_build(&process, module, &options) == NULL && wm_instance_memory(dylink_instance(process)) == kept &&
                  wm_snapshot_read(runtime, dylink_instance(process), state_get, NULL) == NULL,
              "built on the kept memory, nothing run, nothing written into it; the state read over it");
        options.memory = NULL;
        options.store = NULL;
        wm_disable_fuel(runtime);
        check(wm_resume(runtime, &value) == NULL && value == 2,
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

static OsStatus stream_write(void* context, const void* data, uint32_t size)
{
    Stream* s = (Stream*)context;
    uint8_t* more = (uint8_t*)realloc(s->bytes, s->size + size);
    if (!more)
        return OS_STATUS_OUT_OF_MEMORY;
    memcpy(more + s->size, data, size);
    s->bytes = more;
    s->size += size;
    return OS_STATUS_OK;
}

static OsStatus stream_read(void* context, void* data, uint32_t size)
{
    Stream* s = (Stream*)context;
    if (size > s->size - s->at)
        return OS_STATUS_BUFFER_TOO_SMALL;
    memcpy(data, s->bytes + s->at, size);
    s->at += size;
    return OS_STATUS_OK;
}

static const Binary* g_app;

/* The host's module of a task it created, by the task's name. */
static OsStatus find_module(void* context, const char* name, const uint8_t** out_bytes, uint32_t* out_size)
{
    (void)context, (void)name;
    *out_bytes = g_app->bytes;
    *out_size = g_app->size;
    return OS_STATUS_OK;
}

static uint32_t run_to_end(OsTaskHandle task)
{
    OsValue value = {0};
    OsStatus status = OS_STATUS_OK;
    for (uint32_t i = 0; status == OS_STATUS_OK && i < 4000U && task && os_task_get_state(task) != OS_TASK_DEAD; ++i)
        status = os_schedule();
    if (!task || os_task_get_state(task) != OS_TASK_DEAD || os_task_get_return_value(task, &value) != OS_STATUS_OK ||
        value.type != OS_VALUE_TYPE_I32)
        return 0;
    return value.value.i32;
}

static OsTaskHandle task_of(const Binary* app, const char* entry, const char* name)
{
    OsTaskHandle task = NULL;
    if (os_task_create(&task, app->bytes, app->size, entry, name, 64U * 1024U, OS_TASK_PRIORITY_NORMAL) != OS_STATUS_OK)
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

static OsStatus fs_stat(void* context, const char* path, OsFsStat* out)
{
    TestFile* file = fs_file(path);
    (void)context;
    out->type = file ? OS_FS_TYPE_FILE : OS_FS_TYPE_DIRECTORY;
    out->size = file ? file->size : 0U;
    return file || path[0] == '\0' || strcmp(path, "lib") == 0 ? OS_STATUS_OK : OS_STATUS_FILE_NOT_FOUND;
}

static OsStatus fs_open(void* context, const char* path, void** out)
{
    TestFile* file = fs_file(path);
    (void)context;
    if (!file)
        return OS_STATUS_FILE_NOT_FOUND;
    ++file->opens;
    *out = file;
    return OS_STATUS_OK;
}

static OsStatus fs_read(void* context, void* handle, uint64_t offset, void* buffer, uint32_t length, uint32_t* out)
{
    TestFile* file = (TestFile*)handle;
    (void)context;
    *out = offset >= file->size ? 0U : (uint32_t)(file->size - offset < length ? file->size - offset : length);
    memcpy(buffer, file->bytes + offset, *out);
    g_fs.whole_reads += offset == 0U && *out == file->size;
    return OS_STATUS_OK;
}

static void fs_close(void* context, void* handle) { (void)context, (void)handle; }

static OsStatus fs_read_dir(void* context, const char* path, uint32_t index, OsFsDirEntry* out)
{
    (void)context, (void)path, (void)index, (void)out;
    return OS_STATUS_END_OF_DIRECTORY;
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
    static const OsPageStore store = {&os_page_store, 0U, NULL, SLOTS, 8U, slot_write, slot_read, NULL, NULL, NULL, NULL, NULL};
    OsTaskHandle a, b, swapped, patched = NULL;
    uint32_t before;
    uint8_t* changed = (uint8_t*)malloc(g_library.size + 5U);
    uint8_t* renamed = (uint8_t*)malloc(app->size);
    static const uint8_t custom[5] = {0x00, 0x03, 0x01, 'x', 0x00};

    memset(&g_fs, 0, sizeof(g_fs));
    g_fs.files[0] = (TestFile){"lib/library.so", g_library.bytes, g_library.size, 0U};
    g_fs.files[1] = (TestFile){"rary.so", g_library.bytes, g_library.size, 0U};
    with_card();
    check(os_dylink_set_directory("") == OS_STATUS_INVALID_ARGUMENT &&
              os_dylink_set_directory("sd/lib") == OS_STATUS_INVALID_ARGUMENT &&
              os_dylink_set_directory("/sd/lib") == OS_STATUS_OK && g_fs.files[0].opens == 0U,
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

    check(os_page_store_set(&store) == OS_STATUS_OK, "a page store");
    swapped = task_of(app, "app_saved", "swapped");
    before = g_fs.whole_reads;
    check(swapped && os_schedule() == OS_STATUS_OK && os_task_swap_out(swapped) == OS_STATUS_OK,
          "a task linked with the card's library stopped in its work and swapped out");
    if (changed)
    {
        memcpy(changed, g_library.bytes, g_library.size);
        memcpy(changed + g_library.size, custom, sizeof(custom));
        g_fs.files[0].bytes = changed;
        g_fs.files[0].size = g_library.size + (uint32_t)sizeof(custom);
    }
    check(swapped && os_task_swap_in(swapped) != OS_STATUS_OK && os_task_is_swapped(swapped) &&
              g_fs.whole_reads == before + 1U,
          "the file changed on the card while it was out: refused, the task stays swapped out with its state");
    g_fs.files[0].bytes = g_library.bytes;
    g_fs.files[0].size = g_library.size;
    check(swapped && os_task_swap_in(swapped) == OS_STATUS_OK && g_fs.whole_reads == before + 2U &&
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

    check(os_dylink_set_directory("/sd/none") == OS_STATUS_OK && task_of(app, "app_counter", "missing") == NULL,
          "no such file in the directory: the program does not load");
    os_dylink_set_directory(NULL);
    os_shutdown();
    free(changed);
    free(renamed);
}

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
    OsStatus status = OS_STATUS_OK;

    check(os_init(g_dylink, WM_COUNT(g_dylink)) == OS_STATUS_OK, "the kernel, and the loader joins it");
    os_processes_add();
    check(os_dylink_add_library("library.so", g_library.bytes, g_library.size) == OS_STATUS_OK &&
              os_dylink_add_library("library.so", g_library.bytes, g_library.size) == OS_STATUS_INVALID_ARGUMENT,
          "a library by its name; the same name again is refused");
    g_second_by_bytes = shared_module(app, "added by bytes");

    first = task_of(app, "app_counter", "linked-a");
    second = task_of(app, "app_counter", "linked-b");
    check(first && second, "two tasks of the program");
    for (uint32_t i = 0; status == OS_STATUS_OK && i < 4000U && first && second &&
                         (os_task_get_state(first) != OS_TASK_DEAD || os_task_get_state(second) != OS_TASK_DEAD);
         ++i)
        status = os_schedule();
    check(first && second && os_task_get_run_count(first) > 1U && os_task_get_run_count(second) > 1U,
          "fuel switches between the two linked tasks");
    {
        OsValue a = {0}, b = {0};
        check(first && second && os_task_get_return_value(first, &a) == OS_STATUS_OK &&
                  os_task_get_return_value(second, &b) == OS_STATUS_OK && a.value.i32 == 2U && b.value.i32 == 2U,
              "each has the library's data of its own");
    }
    check(run_to_end(task_of(app, "app_counter", "linked-c")) == 2U, "a later one starts with fresh library data");

    /* Saved in the middle of its work, with the library's counter at 1, and read into another task. */
    saved = task_of(app, "app_saved", "saved");
    check(saved && os_schedule() == OS_STATUS_OK && os_task_get_state(saved) == OS_TASK_READY,
          "a linked task stopped by fuel in its work");
    check(saved && os_task_swap_out(saved) == OS_STATUS_UNSUPPORTED, "it does not swap out yet");
    check(saved && os_task_get_snapshot_size(saved, &size) == OS_STATUS_OK && size > 0U &&
              (image = (uint8_t*)malloc(size)) != NULL &&
              os_task_save_snapshot(saved, image, size, &written) == OS_STATUS_OK && written == size,
          "saved: the program's instance and the library's, one memory, one table");
    if (saved)
        os_task_delete(saved);
    again = task_of(app, "app_saved", "again");
    check(again && image && os_task_load_snapshot(again, image, written) == OS_STATUS_OK,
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
        check(os_task_spawn(&a, app->bytes, app->size, NULL, 0, 0, 0) == OS_STATUS_OK &&
                  os_task_spawn(&b, app->bytes, app->size, NULL, 0, 0, 0) == OS_STATUS_OK && os_get_program_count() == 1U,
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
        check(cancelled && os_schedule() == OS_STATUS_OK && os_task_delete(cancelled) == OS_STATUS_OK,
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
        check(sleeper && os_schedule() == OS_STATUS_OK && os_system_save(stream_write, &stream) == OS_STATUS_OK,
              "the whole system saved with a linked task in its work");
        os_shutdown();
        os_init(g_kernel, WM_COUNT(g_kernel));
        os_processes_add();
        check(os_dylink_add() == OS_STATUS_OK &&
                  os_system_restore(stream_read, &stream, find_module, NULL, 0U) == OS_STATUS_OK,
              "after the sleep: the kernel, its loader, and the system restored");
        check(run_to_end(os_task_find_by_id(id)) == 2U, "the linked task goes on to its end");
        os_shutdown();
        free(stream.bytes);
    }

    /* Swap: a linked task in the middle of the library's work leaves RAM whole, its frames to the store, and comes back. */
    {
        static const OsPageStore store = {&os_page_store, 0U, NULL, SLOTS, 8U, slot_write, slot_read, NULL, NULL, NULL, NULL, NULL};
        OsPageStats stats;
        OsTaskHandle fresh, swapped;
        uint32_t whole, result;
        size_t parsed;
        os_init(g_kernel, WM_COUNT(g_kernel));
        os_processes_add();
        os_dylink_add();
        check(os_page_store_set(&store) == OS_STATUS_OK, "a page store of 128 frames, 8 of them in RAM");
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
        check(swapped && os_schedule() == OS_STATUS_OK && os_task_get_state(swapped) == OS_TASK_READY &&
                  os_task_swap_out(swapped) == OS_STATUS_OK && os_task_is_swapped(swapped),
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
            check(imported && os_schedule() == OS_STATUS_OK && os_task_get_state(imported) == OS_TASK_READY &&
                      os_task_swap_out(imported) == OS_STATUS_OK && os_task_is_swapped(imported),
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
            check(sleeper && os_schedule() == OS_STATUS_OK && os_task_swap_out(sleeper) == OS_STATUS_OK &&
                      os_system_save(stream_write, &stream) == OS_STATUS_OK,
                  "a swapped-out linked task, and the whole system saved");
            os_shutdown();
            os_init(g_kernel, WM_COUNT(g_kernel));
            os_processes_add();
            os_dylink_add();
            os_page_store_set(&store);
            check(os_system_restore(stream_read, &stream, find_module, NULL, 0U) == OS_STATUS_OK &&
                      run_to_end(os_task_find_by_id(id)) == 2U,
                  "restored after the sleep, it goes on to its end");
            free(stream.bytes);
        }
        os_shutdown();
    }

    /* Without the loader the program is an ordinary one, and its imports are nothing the kernel has. */
    check(os_init(g_kernel, WM_COUNT(g_kernel)) == OS_STATUS_OK &&
              os_task_create(&missing, app->bytes, app->size, "app_counter", "plain", 64U * 1024U,
                             OS_TASK_PRIORITY_NORMAL) != OS_STATUS_OK &&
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
    OsStatus status = OS_STATUS_OK;
    if (os_task_spawn_path(&task, path, NULL, 0, 0, 0) != OS_STATUS_OK)
        return 0;
    for (uint32_t i = 0; status == OS_STATUS_OK && i < 4000U && os_task_get_state(task) != OS_TASK_DEAD; ++i)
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
                         OS_TASK_PRIORITY_NORMAL) == OS_STATUS_OK &&
              run_to_end(task) == 2U && shared->opens == 4U,
          "paths: a program given as bytes has no $ORIGIN: found by the name");
    {
        /* Back from swap the task is built again with its path: the same file. */
        static const OsPageStore store = {&os_page_store, 0U, NULL, SLOTS, 8U, slot_write, slot_read, NULL, NULL, NULL, NULL, NULL};
        beside->name = "apps/game/lib/library.so";
        check(os_page_store_set(&store) == OS_STATUS_OK &&
                  os_task_spawn_path(&task, "/sd/apps/game/game.wasm", NULL, 0, 0, 0) == OS_STATUS_OK &&
                  os_task_swap_out(task) == OS_STATUS_OK && os_task_swap_in(task) == OS_STATUS_OK &&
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
        check(wm_part_attach(&g_native_imports.part) == NULL &&
                  os_task_create(&task, g_import_path.bytes, g_import_path.size, "app_main", "native", 64U * 1024U,
                                 OS_TASK_PRIORITY_NORMAL) == OS_STATUS_OK &&
                  run_to_end(task) == 40U && shared->opens + imported->opens == opens,
              "paths: the host's native function of that module's name is taken before the library");
        os_task_delete(task);
    }
    os_shutdown();
}

/* A RAM code store: a library's module gets its image as a program's does (wasm-rtos-vm decision 31). */
static uint32_t g_code[64U * 1024U / 4U];

static OsStatus code_write(void* context, uint32_t offset, const void* data, uint32_t size)
{
    (void)context;
    memcpy((uint8_t*)g_code + offset, data, size);
    return OS_STATUS_OK;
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
    check(os_init(g_dylink, WM_COUNT(g_dylink)) == OS_STATUS_OK && os_code_store_add(&store, 1U) == OS_STATUS_OK,
          "code images: the kernel, the loader and a store");
    /* Written while the task is there: its modules go with its end. */
    task = task_of(app, "app_counter", "imaged");
    check(task && os_schedule() == OS_STATUS_OK && os_task_get_state(task) != OS_TASK_DEAD, "code images: a linked task runs");
    for (int i = 0; i < 4 && os_code_store_write_pending() == OS_STATUS_OK; ++i)
        ;
    check(os_code_store_get_stats(&store, &stats) == OS_STATUS_OK && stats.images == 2U && stats.mapped == 2U,
          "code images: the program's and the library's are written and mapped");
    check(run_to_end(task) == 2U, "code images: it goes on from them to its end");
    check(run_to_end(task_of(app, "app_counter", "mapped")) == 2U && os_code_store_get_stats(&store, &stats) == OS_STATUS_OK &&
              stats.images == 2U && stats.mapped == 4U && os_code_store_write_pending() == OS_STATUS_NO_READY_TASKS,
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
    return NULL;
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
    check(os_init(g_dylink, WM_COUNT(g_dylink)) == OS_STATUS_OK && wm_part_attach(&g_test_imports.part) == NULL &&
              os_dylink_add_library("console.so", g_console.bytes, g_console.size) == OS_STATUS_OK,
          "providers: the kernel, the loader, the host's test table and console.so by bytes");
    check(os_task_create(&task, g_provider_app.bytes, g_provider_app.size, "app_main", "none", 64U * 1024U,
                         OS_TASK_PRIORITY_NORMAL) != OS_STATUS_OK,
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
                         OS_TASK_PRIORITY_NORMAL) != OS_STATUS_OK,
          "providers: a provider whose library is not there does not link");
    /* Its library still not there: with the host's function it is not even looked for. */
    check(wm_part_attach(&g_console_imports.part) == NULL && run_to_end(task_of(&g_provider_app, "app_main", "native")) == 40U,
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
    OsStatus status = OS_STATUS_OK;
    for (uint32_t i = 0; status == OS_STATUS_OK && i < 100000U && task && os_task_get_state(task) != OS_TASK_DEAD; ++i)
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
    check(os_init(g_dylink, WM_COUNT(g_dylink)) == OS_STATUS_OK &&
              os_dylink_add_library("runtime.so", g_runtime.bytes, g_runtime.size) == OS_STATUS_OK,
          "C libraries: the kernel, the loader, runtime.so by bytes");
    check(os_task_create(&task, g_runtime_app.bytes, g_runtime_app.size, "app_main", "no-wasi", 64U * 1024U,
                         OS_TASK_PRIORITY_NORMAL) != OS_STATUS_OK,
          "C libraries: without WASI added, a library's WASI import is missing");
    check(wm_part_attach(&os_wasi.part) == NULL && run_to_end(task_of(&g_runtime_app, "app_main", "runtime")) == 64U,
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
        check(os_output_port_set(&port) == OS_STATUS_OK &&
                  os_dylink_add_library("libc.so", libc.bytes, libc.size) == OS_STATUS_OK &&
                  os_task_create(&task, g_libc_app.bytes, g_libc_app.size, "_start", "libc", 64U * 1024U,
                                 OS_TASK_PRIORITY_NORMAL) == OS_STATUS_OK &&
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

int main(void)
{
    Binary app;
    if (wm_parts_attach(g_engine, WM_COUNT(g_engine)) != NULL)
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
    /* Before kernel() adds library.so by bytes: the search's last place is then the library directory. */
    paths();
    kernel(&app);
    bytes_first(&app);
    code_images(&app);
    providers();
    /* program_libc.wasm is built only where the WASI SDK is. */
    (void)load("test/program_libc.wasm", &g_libc_app);
    libraries_of_c();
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
