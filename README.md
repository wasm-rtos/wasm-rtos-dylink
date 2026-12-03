# wasm-rtos-dylink

**`dylink.0` shared libraries for [wasm-rtos](https://github.com/wasm-rtos/wasm-rtos)
and [wasm-rtos-vm](https://github.com/wasm-rtos/wasm-rtos-vm).** A
position-independent program (`clang -pie`) and the libraries it needs
(`clang -shared`) run as one process: one linear memory, one function
table, calls between them straight into each other's code, as with ELF
shared objects. The format is the tools' convention,
[DynamicLinking.md](https://github.com/WebAssembly/tool-conventions/blob/main/DynamicLinking.md),
followed as `wasm-ld` writes it.

A library is parsed once, for every process linked with it, and freed
with the last of them (decision 2): a second task of the program costs
its memory and state, not the library again.

A build that does not call `os_dylink_add` has none of this: the linker
leaves it out, as it leaves out a driver nobody registers.

## Libraries on a card

A module says where its libraries are as the convention has it: its
runtime paths (`clang -pie ... -Wl,-rpath,'$ORIGIN/lib'`, `$ORIGIN` the
module's own directory, a library's too) are looked in first; then a
library is found by its name, among those added by bytes, then in the
library directory (decision 4). By an extension a host adds
(`os_dylink_import_paths_add()`, nothing linked without it), a program may
instead name a library by its imports' module
(`import_module("lib/libui.so")`); the host is still asked first for every
import. A library from the directory is linked as the file there, opened when it links, not before: mapped where the file
system can (a library in flash runs in place), read into RAM otherwise.
Processes linked with a file of the same contents share one copy and
one parsed module of it; a process holds them until it is freed, so a
swapped-out task holds none, and reads it again when it comes back. A file changed on the card meanwhile
is not the one saved and is refused. A library added by bytes under the
name is taken before the directory's file. A new `.so` on the card needs
no line of firmware; a build that never sets a directory carries none of
the files' code, and finds no library in a file (decisions 1, 4).

## Imports from a library

What a program imports from a module, WASI's or a board's, the host may
give as a `.wasm` instead of the firmware's code (decision 5):

```c
static const DylinkProvider providers[] = {{"wasi_snapshot_preview1", "wasi.so"}};
os_dylink_set_providers(providers, 1);
```

A function imported from that module, that no native table gives, is the
library's: found as any library is, an instance in each program's memory,
reading its addresses as they are. The program is the same file either
way. Nothing is linked without the call.

## Programs with the C library

A program built as any C program is, as a position-independent executable
(`clang --target=wasm32-wasip1 -fPIC -Wl,-pie app.c`), links with the WASI
SDK's `libc.so` added as a library (decision 6). That `libc.so` is the
whole C library, 204 KB of its data in every program's memory: fine on a
computer, too much for a board, where such a program needs a C library
built for it, or none.

## What it is made of

| File | What it is |
|---|---|
| `dylink.c`, `dylink.h` | The convention on the interpreter's public `wm.h` alone: any host can use it |
| `os_dylink.c`, `os_dylink.h` | The kernel's loader (`OsLoader`, wasm-rtos decision 16), the libraries by name and from a directory |

It is one way of making a program out of modules, joined to the kernel
the way drivers are; another way is written the same way, on the same
functions (wasm-rtos-vm decision 23: `wm_module_imports`,
`wm_instance_link_function`, `wm_table_set`...).

## API

### On the kernel (`os_dylink.h`)

```c
#define OS_DYLINK_MAX_LIBRARIES 16U            /* libraries os_dylink_add_library keeps at most */
#define OS_DYLINK_STACK_SIZE (64U * 1024U)     /* the stack in each process's memory, after every module's data */
#define OS_DYLINK_MAX_FILES 8U                 /* library files open at once */

OsStatus os_dylink_add(void);   /* the loader joins the kernel, after os_init; then tasks of dylink.0 programs link */
/* A library under the name programs list as needed; the name and bytes stay the caller's while programs use them. */
OsStatus os_dylink_add_library(const char* name, const uint8_t* bytes, uint32_t size);
/*
 * Library files, and their directory: libui.so is <path>/libui.so unless a module's runtime path (-rpath,
 * $ORIGIN) has it first, or it was added by bytes. Once called, files are opened; NULL leaves no directory.
 */
OsStatus os_dylink_set_directory(const char* path);
/* Our extension: a library named by the module of a program's imports (import_module("lib/libui.so")). */
void os_dylink_import_paths_add(void);
/* The library that gives what programs import from a module, when no native table does; a table in flash. */
void os_dylink_set_providers(const DylinkProvider* providers, uint32_t count);
```

### On the interpreter alone (`dylink.h`)

For a host of its own on `wm.h`: a program and its libraries built into
one process, nothing run until `dylink_start`.

```c
typedef struct Dylink Dylink;
/* A library by its needed name: a module the host keeps, or one it loads in store. */
typedef WmResult (*DylinkFind)(void* context, WmStore* store, const char* name, WmModule** out);
/* The host's function module imports (its type: wm_module_import_type of module), or *out NULL. */
typedef WmResult (*DylinkHost)(void* context, const WmModule* module, const char* import_module,
                               uint32_t module_length, const char* name, uint32_t name_length, WmFunc** out);
typedef struct DylinkOptions
{
    void* context;          /* find's */
    DylinkFind find;
    DylinkHost host;        /* asked first for every function import, with the module importing: or NULL, the modules' */
    void* host_context;
    uint32_t stack_size;    /* the stack in linear memory; 0 for 64 KiB */
    WmMemory* memory;       /* NULL; or a memory kept from an earlier process of the same modules (swap) */
    WmStore* store;         /* where the process is made; NULL: one of its own */
    const char* path;       /* where the program is: $ORIGIN for its runtime paths; NULL: none */
} DylinkOptions;

int         dylink_is(const WmModule* module);   /* whether the module has a dylink.0 section */
WmResult    dylink_build(Dylink** out, WmModule* program, const DylinkOptions* options);   /* made and linked */
WmResult    dylink_start(Dylink* process, WmRuntime* runtime);   /* start functions, relocations, constructors */
WmInstance* dylink_instance(const Dylink* process);              /* the program's, to call its exports */
void        dylink_free(Dylink* process);                        /* then free the store */
void        dylink_import_paths_add(void);   /* our extension: a library named by its imports' module (decision 4) */
typedef struct DylinkProvider { const char* module; const char* library; } DylinkProvider;
void        dylink_set_providers(const DylinkProvider* providers, uint32_t count);   /* decision 5 */
```

A program and the library it needs, on the kernel, built and run in CI:
[rtos/dylink](https://github.com/wasm-rtos/wasm-rtos-examples/tree/main/rtos/dylink) in wasm-rtos-examples.

## Saving and swapping a linked program

The program's instance is saved with every instance linked to it (a call
stopped inside a library, the shared memory, table and globals), and read
back into a process built again from the same program and libraries:
`os_task_save_snapshot`, `os_system_save` and deep sleep work for a linked
task as for any. A library that is not the one saved is refused.

A linked task swaps out as any (`os_task_swap_out`): its frames go to the
page store and the rest of the process is freed, the memory staying in
the task's store; back from swap the program is built on that memory and
the libraries are bound to it, with nothing written into it and nothing
started again. Whether the program defines its memory or imports one
dylink made (`--import-memory`), it swaps.

## Building and checking

Add `dylink.c` and `os_dylink.c` to a wasm-rtos build. `tools/check.sh`
runs the test on the kernel next to this repository (`KERNEL`, by default
`../wasm-rtos`, and its `vm/`, or `VM`); `test/build.sh` builds the
test's program and library with clang and `wasm-ld`, which are kept next
to their sources.

Released into the public domain (the Unlicense), as the rest of wasm-rtos.
