/*
 * dylink.0 (WebAssembly/tool-conventions, DynamicLinking.md) on
 * wasm-rtos-vm's public API: a position-independent program (clang -pie)
 * and the shared libraries it needs (clang -shared) are instances in one
 * runtime, sharing one linear memory and one function table, like an ELF
 * process. Calls between them go straight in, so fuel and stops work across
 * modules as within one.
 *
 * Built in two steps, as the interpreter instantiates: dylink_build makes
 * and links every instance and runs none of their code; dylink_start runs
 * their start functions, relocations and constructors, dependencies first.
 * The same program and libraries build the same instances, so a snapshot of
 * the program's instance reads back into a process built again.
 */
#ifndef DYLINK_H
#define DYLINK_H

#include "wm.h"

/*
 * dylink's reasons (wasm-rtos-vm decision 37), 0x3000 on: why a link
 * failed, in wm_last_reason() beside the code; their texts are the part
 * dylink_error_texts. DYLINK_CODE_OF_x is the code reason x fails with.
 */
enum
{
    DYLINK_REASON_BASE = 0x3000,
#define WM_REASON(name, code, text) DYLINK_REASON_##name,
#include "dylink_reasons.def"
#undef WM_REASON
    DYLINK_REASON_END
};
enum
{
#define WM_REASON(name, code, text) DYLINK_CODE_OF_##name = WM_##code,
#include "dylink_reasons.def"
#undef WM_REASON
};
/* Fails with a reason of dylink_reasons.def: wm_fail with its code, -code returned. */
#define DYLINK_FAIL(name) wm_fail(DYLINK_CODE_OF_##name, DYLINK_REASON_##name)
extern const WmReasonTexts dylink_error_texts;

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Dylink Dylink;

/*
 * Finds a library the program needs, loaded: by a dylink.0 "needed" name,
 * or by a path where a module's runtime paths say (decision 4), passed
 * over when it gives nothing there; then by the name. Loaded:
 * a module the finder keeps (one of the engine's, shared by processes, that
 * tells it when its last instance goes: wm_module_on_unused), or one it
 * loads in store for this process alone (wm_module_load_in), freed with it.
 * The process never frees a module.
 */
typedef int (*DylinkFind)(void* context, WmStore* store, const char* name, WmModule** out);

/* The host's function module imports (its type: wm_module_import_type of module), or *out NULL. */
typedef int (*DylinkHost)(void* context, const WmModule* module, const char* import_module,
                               uint32_t module_length, const char* name, uint32_t name_length, WmFunc** out);

/* A library that gives the functions programs import from a module (decision 5): a name or path, as in "needed". */
typedef struct DylinkProvider
{
    const char* module;
    const char* library;
} DylinkProvider;

typedef struct DylinkOptions
{
    void* context;
    DylinkFind find;
    /*
     * Asked first for every function import of every module (module, the
     * one importing it): a host function, or *out left NULL for the
     * modules to define it. Other kinds of imports are the convention's.
     */
    DylinkHost host;
    void* host_context;
    /* The stack in linear memory, after every module's data; 0 for 64 KiB. */
    uint32_t stack_size;
    /*
     * NULL, or the memory store kept from an earlier process of the same
     * program and libraries (back from swap): the program and the libraries
     * are bound to it, nothing written into it (wm_instance_new_with_memory),
     * whether the program defines it or imports it; dylink_start is then not
     * called.
     */
    WmMemory* memory;
    /*
     * Where the process is made (decision 3): instances, the memory and table
     * when the program imports them, globals, and its own records, which
     * dylink_free frees; the rest goes with the store (wm_store_free), or all
     * but the memory (wm_store_release). NULL: a store of the process's own,
     * in the program's engine, which dylink_free frees. A store of another
     * engine than the program's is refused before any library is looked for
     * (decision 9). A failure's reason is kept in the store's engine.
     */
    WmStore* store;
    /*
     * Where the program is (a file's path), or NULL: its "$ORIGIN", the
     * directory its runtime paths and its relative paths start from.
     */
    const char* path;
} DylinkOptions;

/*
 * An extension of ours (decision 4), a part (wm.h) there once a host lists
 * it: a function imported from a module whose name ends in ".so", that the
 * host does not give, is that library's (import_module("lib/libui.so") in
 * C); a path is found as one in "needed". Programs that use it link only
 * here.
 */
extern const WmPart dylink_import_paths;
/*
 * Modules whose functions libraries give (decision 5), a part of kind
 * dylink_providers: a function imported from one, that the host does not
 * give, is its library's, found as one in "needed" is. For processes built
 * after it is attached; detached, none. A build that never lists it has
 * none of the code.
 *
 *     static const DylinkProvider wasi[] = {{"wasi_snapshot_preview1", "wasi.so"}};
 *     static const DylinkProviders providers = {&dylink_providers, wasi, 1};
 */
typedef struct DylinkProviders
{
    WmPart part;
    const DylinkProvider* providers;
    uint32_t count;
} DylinkProviders;
extern const WmPartKind dylink_providers;

/* Whether the module has a dylink.0 section. */
int dylink_is(const WmModule* module);

/*
 * The program and the libraries it needs, instantiated and linked in the
 * store, none of their code run. The modules stay the caller's and the
 * finder's. The process is kept on failure too, so that dylink_free
 * releases it. The options need not outlive the call.
 */
int dylink_build(Dylink** out, WmModule* program, const DylinkOptions* options);
/* Start functions, data relocations and constructors, dependencies first; once. */
int dylink_start(Dylink* process, WmRuntime* runtime);
/* The program's instance. */
WmInstance* dylink_instance(const Dylink* process);
void dylink_free(Dylink* process);

#ifdef __cplusplus
}
#endif

#endif
