# Changelog

## Unreleased

- **The test runs in both of the interpreter's loops** (wasm-rtos-vm
  decision 73). Nothing changes in the linker itself: it links modules of
  either loop. The check of code images went with them (the kernel's
  decision 29).

- **Kinds' initializers are designated** (`.name =`, `.attach =`), so a
  field the engine adds to `WmPartKind` at the end (its methods,
  wasm-rtos-vm decision 68) needs no change here.

- **The loader's settings are the default engine's**: `os_dylink_library`,
  `os_dylink_directory`, `dylink_import_paths` and `dylink_providers` are
  marked `default_engine` (wasm-rtos-vm decision 67); another engine
  refuses them. A library listed again with the same name, bytes and
  size is the one kept, so a kernel started again with its list starts;
  the name for other bytes fails with `LIBRARY_TWICE`, one library too
  many with `TOO_MANY_LIBRARIES`, no name or bytes with `LIBRARY_EMPTY`.

- **The files' code is linked only with a directory** (decision 10):
  closing images and settling the file cache go through the finder that
  `os_dylink_set_directory` sets; a system without a directory links no
  file system (2,408 bytes of RAM on a Black Pill board check).

- **The test makes its second engines with `wm_engine_new`** and frees
  them once their processes are gone; an engine with a process linked
  is refused (wasm-rtos-vm decision 67).

- **A failed build leaves nothing in the loader's cache** (decision 9):
  what a build found is held for it until it ends, and goes then unless a
  process or a build still in progress links it. `dylink_build` without a
  store makes one in the program's engine, refuses a store of another
  engine before looking for libraries, and keeps its reasons in the
  engine of the process's store.

- **A library's module in each engine** (decision 8): processes of an
  engine share one module of a library, loaded with `wm_module_load_in`
  in the engine of their store; one image of a file's contents serves
  every engine and closes with the last module that reads it. The search
  keeps its reasons in the searching engine.

- **Linker records follow the process store during nested builds**
  (decision 7). The kernel loader keeps its library registry together.

- **Parts' kinds have `first`** (wasm-rtos-vm decision 38): every kind sets
  it, 0; the engine attaches allocators first wherever they are listed.

- **Errors are the engine's codes** (wasm-rtos-vm decision 37): every call
  returns 0 or `-WM_E...`; dylink's reasons are 0x3000 on
  (`dylink_reasons.def`), their texts the part `dylink_error_texts`.

- **Parts** (the engine's decision 35, the kernel's 23): the loader and
  what it is given are parts of the host's list, constant structures
  whose first field is their kind: the loader `os_dylink_loader` (an
  `OsLoader`), `OsDylinkLibrary`, `OsDylinkDirectory`, and in `dylink.h`,
  for a host on the interpreter alone too, `dylink_import_paths` and
  `DylinkProviders`. They replace `os_dylink_add`,
  `os_dylink_add_library`, `os_dylink_set_directory`,
  `os_dylink_import_paths_add`, `os_dylink_set_providers`,
  `dylink_import_paths_add` and `dylink_set_providers`, which are no
  longer public.

- The kernel's headers by their new names (`wasm-rtos/os.h`,
  `wasm-rtos/fs.h`): a build adds the kernel's, the devices' and the
  interpreter's `include/` and their `source/*.c`.

- **A program with the C library, as compilers build it** (decision 6): a
  program built with `-fPIC -Wl,-pie` and the WASI SDK's `libc.so` links
  and runs. `DylinkOptions.host` is a `DylinkHost`, which gets the module
  importing (with wasm-rtos decision 16, a library's WASI calls the kernel
  lacks answer `ENOSYS`); `__stack_low`, `__stack_high`, `__heap_base` and
  `__heap_end` are given through `GOT.mem` too. Needs wasm-rtos-vm's
  extended constant expressions (its decision 32).
- **A library gives what programs import from a module** (decision 5,
  wasm-rtos decision 20): `os_dylink_set_providers` (`dylink_set_providers`
  on the interpreter alone) with a table in flash,
  `{"wasi_snapshot_preview1", "wasi.so"}`: a function imported from that
  module, that the host does not give, is the library's, an instance in
  each program's memory. Nothing linked without the call.
- A program's memory that cannot grow to what dylink.0 asks says "out of
  memory"; "memory too large" is for a size past the memory's limits.
- **dylink.0 out of the interpreter and the kernel** (wasm-rtos decision
  16, wasm-rtos-vm decision 23): what was `wm_dylink.c` in wasm-rtos-vm,
  written on its public `wm.h` (`dylink_build`, `dylink_start`,
  `dylink_instance`, `dylink_free`), and a loader of the kernel
  (`os_dylink_add`, `os_dylink_add_library`) in place of `OS_HAS_DYLINK`
  and `os_wasm_library_register`.
- Built in two steps, as the interpreter instantiates: nothing runs while
  the process is built, its start functions, relocations and
  constructors run after. A linked task is saved, put to deep sleep and
  read back as any, and swaps out as any (kernel decision 17): back from
  swap the program is built on its memory kept apart and the libraries
  bound to it, nothing written into it, nothing started again
  (`DylinkOptions.memory`).
- A function import a library re-exports from the host is linked; it was
  left unresolved.
- **Libraries from a directory of the file system** (decision 1):
  `os_dylink_set_directory("/sd/lib")`, and a program needing `libui.so`
  links `/sd/lib/libui.so`: mapped where the file system can (run in
  place), read into RAM otherwise, one copy for the processes linked with
  the same contents, held until a process is freed (swapped out or
  ended). New libraries on the card need no new firmware.
- **A library is parsed once, for every process linked with it**
  (decision 2): a library added by bytes or a file of the directory keeps
  one module while processes use it, freed with the last; a swapped-out
  task holds none.
- **A process is built in its task's store** (decision 3, on
  wasm-rtos-vm decision 25 and wasm-rtos decision 18):
  `DylinkOptions.store` (the last field); everything `dylink_build` makes
  goes in it, its records too, and goes with it, the memory staying when
  the task swaps out. A program that imports its memory now swaps out too.
  `find` gains the store: it gives a module it keeps, or one loaded in the
  store; the process never frees a module. The same library under two
  names in one process is one library. The loader's libraries and files
  keep a module of the engine and are told of its last instance
  (`wm_module_on_unused`): the counts of decision 2 go.
