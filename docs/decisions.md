# Decisions

What wasm-rtos-dylink decided, why, and what was built. The kernel's
decisions 16 and 17 (wasm-rtos) and the interpreter's 23 and 24
(wasm-rtos-vm) made this repository; they are not repeated here.

## 1. Libraries from a directory of the file system

**Decided and built (2026-11-28).** The user: «пусть сразу как
/sd/lib/.so просто почему не написать к файлу путь?»; against a search
through directories: «дак зачем поиск если можно сразу путь указать?»;
and, after a path for each library and libraries named by programs were
weighed: «значит решение с директорией лучшее да? надо прописать почему
не из программ покрайне мере пока что можно благодаря директории не
обновляя прошивку добавлять новые».

### Problem

`os_dylink_add_library` takes a library as bytes in memory. A library in
flash the processor reads runs in place that way; a library on an SD
card does not run at all, unless the host reads it into RAM itself and
keeps it there for good. A program on the card runs by its path
(`spawn-path`, kernel decision 9); the libraries it needs cannot be put
next to it.

The program cannot name the path itself: `wasm-ld` writes a needed
library as its file name alone (`libui.so`, whatever path it was linked
from; `--soname` changes only the name section). Writing a path into the
`dylink.0` section would take a tool of our own after the linker, so the
same `.wasm` would no longer come from any compiler as it is.

### Decision

**The host names one directory; a needed library is the file of that
name in it.** No search: the path is the directory and the name, one
file opened.

```c
/*
 * The directory of libraries: a program (or a library) needing libui.so
 * gets <path>/libui.so, unless a library was added by bytes under that
 * name. The path stays the caller's; called again, it replaces the one
 * before for programs linked after. With the kernel's file system only.
 */
OsStatus os_dylink_set_directory(const char* path);
```

```c
os_fs_mount("/sd", &sd_driver, &sd);
os_dylink_add();
os_dylink_set_directory("/sd/lib");      /* libui.so is /sd/lib/libui.so */
os_task_spawn_path(&task, "/sd/apps/app.wasm", NULL, 0, 0, 0);
```

- **New libraries without new firmware**: a `.so` copied into the
  directory is linked by every program that needs it, on every board,
  with no line of the firmware changed. A library that needs another
  finds it the same way.
- **Opened when linked**: nothing is read when the directory is set; a
  library no program runs takes no RAM, and a file replaced on the card
  is seen by the next program linked.
- **Opened the way programs are**: as `spawn-path` opens a program
  (`os_fs_image_open`): mapped when the file system can map it (a
  library in flash runs in place, no copy), read into RAM otherwise.
- **Shared by contents**: processes linked with a file of the same size
  and the same bytes (compared in pieces, `os_fs_file_matches`, before
  anything is read whole) share one copy; a file replaced on the card is
  a new copy, the processes linked before keep theirs. As kernel decision
  9 shares programs.
- **Held while linked**: a process holds its libraries' files from its
  build to its free. Swapping a task out frees its process (kernel
  decision 17), so a swapped-out task holds no library in RAM; back from
  swap the file is opened and read again. A library that changed while
  the task was out is not the one saved: the interpreter's check refuses
  it (`wm_snapshot_invalid`, wasm-rtos-vm decision 23), never linked over
  the kept memory. The host's `os_task_swap_in` then answers the error and
  keeps the task's state (it can come back once the file is the same: a
  card taken out and put back); the scheduler bringing it back ends the
  task with the error, as for any task that cannot come back (the
  kernel's rule, unchanged here). Deep sleep the same.
- **A name is a file name**: a needed name with `/` in it, or `.` or
  `..`, is not opened in the directory (it cannot leave it). Since
  decision 4 a program may give a library's path in a section of its own;
  the needed name stays a file name.
- **Bytes first**: a library added by bytes under the name is taken
  before the directory's file, so a board can put one in flash over the
  card's.
- At most `OS_DYLINK_MAX_FILES` (8) library files are open at once; one
  more is unlinkable.
- Built only with the kernel's file system (`OS_HAS_FS`; since kernel
  decision 20 the file system is there once a host mounts one, and the
  flag is gone); `os_dylink.c`
  includes the kernel's `fs.h` for it, as the host does to mount. A build
  that never calls `os_dylink_set_directory` carries none of the files'
  code (it sets the two functions the loader calls), as kernel decision 3
  has it.

### Why

- A program and its libraries on the card are then files and nothing
  else: the firmware says once where libraries live, the card says which
  there are.
- One directory is not a search: each name is one path, one file opened.
- It is the program path's own way (open, map or read, share by
  contents), so a library in flash or on a card behaves as a program
  there does.
- Holding files only while linked gives RAM back on swap, the point of
  paging a task out.

### Instead

- **The path in the program**: the linker does not write one (see
  Problem); a tool of our own to write it would make the file depend on
  our build.
- **A path for each library** (`os_dylink_add_library_file("/sd/lib/libui.so")`):
  the clearest to read, but each new library is a line of firmware and a
  board updated.
- **Several directories looked through in turn**: a search, for a choice
  nobody needed yet; a library in flash over the card's is the one added
  by bytes.
- **Libraries named by programs, not by the firmware — not now.** A
  program's libraries are linked before any of its code runs (`build`,
  then `start`), so a program cannot say where its own are. What is left:
  - a program (a shell, the first program started) sets libraries for
    the programs after it: a new ABI call, so ABI 1.9 (1.x is frozen at
    1.8, kernel decision 8), and a rule for which program may change what
    others link;
  - a program opens a library by path while it runs and takes its
    functions by name: the memory and the table grow while it runs, and
    swap and snapshots would have to open the same libraries again in the
    same order.
  The directory already lets new libraries come without new firmware;
  either of these can come later on top of it, with a decision of its
  own.
- **Read every library when the directory is set**: RAM for libraries
  nobody runs, and a file changed on the card never seen.
- **Hold the files across swap**: a swapped-out task would keep its
  libraries' copies in RAM.

### Steps

| # | What | Where | Status |
|---|---|---|---|
| 1 | `os_dylink_set_directory`; the directory's file after the libraries by bytes; names that are not file names refused | `os_dylink.c`, `os_dylink.h` | done |
| 2 | Open library files: opened through `os_fs_image_open` when linked, shared by contents, held by each process and released by its free | `os_dylink.c` | done |
| 3 | Test: a library from a file system that maps it (run in place, nothing read) and from one that cannot (read); nothing opened when the directory is set; two processes share one copy; their processes freed, the copy goes; swapped out the copy goes and back it is read again; a file changed while swapped out is refused (`os_task_swap_in` answers it, the state kept) and the task comes back once it is the same; bytes before the directory's file; a needed name that is a path not opened; a missing file is unlinkable; each rule broken on purpose fails the test | `test/test.c` | done |
| 4 | Boards: a program and its library from the SD card on the ESP32, swapped out and back | board tests (local) | done |
| 5 | README, CHANGELOG, Roadmap | all | done here; Roadmap |

### Built

As on paper. A process of the loader is now a small record of its own
(the linked instances and a mask of the files it holds), so files can be
released when it is freed. Checked: `tools/check.sh`, 48 checks in each
of its three builds (sanitizers, and every memory paged); broken on
purpose, one at a time (no sharing by contents, no release on free, the
directory before the libraries by bytes, no file-name check, a relative
directory accepted), each fails the test. Not checked here: a library
that needs another from the directory (the test has one library; the
dependencies are followed as for libraries by bytes), and more than
`OS_DYLINK_MAX_FILES` open at once.

On the ESP32 (no PSRAM, SD card over SPI, a swap file of 64 frames on
the card and 4 in RAM; the test's program and library as they are, 64 KiB
pages): the program from the card by its path, its library from
`/sd/lib`, linked in 67 ms; two tasks of it, one copy of the library; a
task stopped inside the library swapped out (3 frames to the card) and
back in 57 ms, its library read again; a library changed on the card
while it was out refused (`snapshot does not fit this module or
runtime`), the task back once the file was the same. Twice in a row, the
same free heap after each (no leak).

Sizes on a Cortex-M4 (`-Os`, sections the linker keeps): with no
directory set, +128 bytes of code and +8 of RAM over the loader before
(the process record, two pointers); with `os_dylink_set_directory`
called, +554 bytes of code and +228 of RAM (the table of open files).

## 2. A library is parsed once, for every process linked with it

**Decided and built (2026-11-28).** Hole (a) of the list after the swap.

### Problem

Each process parses its own module of every library it links: `find`
answers `wm_module_load` over the library's bytes each time, and
`dylink_free` frees the module with the process. The bytes are shared
(decision 1 for files; the caller's bytes for libraries added by bytes),
the parsed module is not. Measured (64-bit): the test's library, 1261
bytes, is 2032 bytes of module in each process; a program of the size of
the tour (40 KB with `printf`) is 31 KB of module (wasm-rtos-vm decision
7), and a library of that size would cost as much in every process
linked with it. Kernel decision 9 stopped this for programs; libraries
still pay it.

### Decision

**A library's module is loaded once and shared**, as kernel decision 9
shares a program's.

- **dylink.c**: `DylinkOptions` gains `release(context, module)`, its
  last field (an initializer written before still builds), called by
  `dylink_free` for each library's module instead of `wm_module_free`
  (the instances go first, as now). `find`'s module is then lent, not
  given. Without `release`, as now: the process owns what `find` gives.
  `dylink_free` keeps the context it needs for it.
- **os_dylink.c**: each library the loader knows (added by bytes, or an
  open file of the directory) keeps its module and a count of the
  processes using it; `find` loads it on the first and lends it after,
  `release` frees it on the last. A swapped-out task holds none (its
  process is freed, kernel decision 17); back from swap it takes the
  module again, or loads it if nobody had it.
- **The same file under two names** in one process (two needed names, one
  contents): the second gets a module of its own, as two libraries did
  before; one module cannot be two objects of a process.
- **What stays per process**: instances, the memory and table, globals,
  the GOT: everything `dylink_build` makes.
- **Nothing in the interpreter or the kernel changes**: instances of one
  module already share it (kernel decision 9).

### Why

- A module and its decoded code never change while instances use them;
  the interpreter already lets instances of one module share it (kernel
  decision 9 runs on that).
- The library's code is the bulk of a process that links it; a second
  process of the same program then costs its memory and state, not the
  library again.

### Instead

- **Share in dylink.c itself** (a cache of modules by bytes): dylink.c
  works on any host, and which bytes are the same library is the host's
  knowledge (by name, by file contents).
- **A module that counts its own users in the interpreter**: one more
  rule in `wm.h` for what a counter in the loader does.
- **Keep the module while no process uses it**: RAM for a library
  nobody runs; it is parsed again when needed, as a program is.

### Steps

| # | What | Where | Status |
|---|---|---|---|
| 1 | `DylinkOptions.release`; `dylink_free` lends modules back | `dylink.c`, `dylink.h` | done |
| 2 | Libraries by bytes and files of the directory keep a shared module with its count | `os_dylink.c` | done |
| 3 | Test: two processes of the program, one module of the library; freed, it goes; swapped out, it goes and comes back; a file changed is a new module, the old one stays with its processes; dylink.c alone without `release` as before; each rule broken on purpose fails the test | `test/test.c` | done |
| 4 | Boards: the heap of two linked tasks before and after (ESP32 with the card) | board tests (local) | done |
| 5 | README, CHANGELOG | here | done |

### Checks

- `tools/check.sh`, 64 checks, each of the three builds. The test counts
  the interpreter's memory (`wm_set_allocator`): a second task of the
  program costs the library's module less than the first (1912 bytes on
  a 64-bit computer, the module predecoded), by bytes, from a mapped file
  and from a file read into RAM, and the three cost the same; the first
  freed, the second runs on; the last freed, the memory is as before; a
  task made while the only linked one is swapped out costs as the first
  did; a file changed while a process runs gets a new module and both
  run to their end. The test's page store grew to 128 frames: 64 did not
  hold a second task beside one swapped out.
- Each rule broken on purpose fails the test (10): `dylink_free` freeing
  lent modules; `release` not called; a library parsed per process, by
  bytes or from a file; a module never freed, by bytes or from a file;
  a lent module freed by `release`, either kind; users not counted; the
  loader passing no `release`.
- Cortex-M4 (`-Os`, both objects whole): +34 bytes of code in `dylink.c`,
  +256 in `os_dylink.c`; +160 bytes of RAM (a module and a count for each
  of the 16 libraries, a module for each of the 8 files).
- ESP32 with the card, the test's program and library from it, run twice
  in a row, before and after: every check passes (16). The second linked
  task takes 26676 bytes of heap, 28248 before (−1572, the library's
  module); the first 29740 in both. Linked from the card in 70 ms (66),
  back from swap in 58 ms (57). The free heap after shutdown is the same
  after each run (250140): nothing leaks; 160 bytes less than before,
  the loader's tables in RAM.
- **Not with `OS_HAS_MEMORY_ACCOUNTING=1`**: the module is charged to the
  task that parsed it, and freed after that task is gone the count is
  written into freed memory (AddressSanitizer). The kernel's own shared
  programs (kernel decision 9) do the same: two tasks spawned of one
  program, the first deleted, then the second. A kernel matter, open.

## 3. A process is built in its task's store

**Decided and built (2026-11-28).** On wasm-rtos-vm decision 25 and
wasm-rtos decision 18.

### Problem

`dylink.c` owns what it builds by rules of its own: `owns_memory`,
`owns_table`, a list of the globals it made, instances freed before the
memory and table they share, and the modules `find` gave, freed or given
back (`release`, decision 2). `os_dylink.c` counts the processes of each
library and file (`users`, `references`, a mask of each per process).
Those are the engine's questions, and decision 25 of the engine answers
them with a store.

### Decision

- **`DylinkOptions.store`** (the last field): `dylink_build` makes
  everything in it: instances, the memory and table when the program
  imports them, globals, and its own records. `dylink_free` frees its
  records; the rest goes with the store (or with `wm_store_release` when
  the task swaps out). `owns_memory`, `owns_table`, the list of globals
  and the order go. Without a store, `dylink_build` makes one of its own
  and `dylink_free` frees it: a host on `wm.h` alone is unchanged.
- **Modules**: `find` is given the store, and gives a module of the
  engine that its owner keeps, or one loaded in the store
  (`wm_module_load_in`), freed with it. `dylink_free` never frees a module,
  so `DylinkOptions.release` (decision 2) goes before it is released (this
  repository is not at 1.0 yet).
- **Back from swap** the program is built on the memory the store kept
  whether it defines it or imports one this process made: a program
  linked with `--import-memory` swaps out too.
- **`os_dylink.c`**: a library by bytes and a file of the directory keep
  their module of the engine and are told when its last instance goes
  (`wm_module_on_unused`): the module is freed then, and a file's image
  closed. `users`, `references`, the masks and the loader's own process
  record go: its process is the `Dylink`.
- **The same module under two names** in one process (one file, two
  needed names) is one library, linked once: one module cannot be two
  objects of a process, and loading the same bytes twice would be the
  copy decision 2 removed.

### Why

- dylink keeps only what is dylink.0's: the convention, the GOT, the
  order of start functions. Who owns an object is the engine's.

### Instead

- **Keep decision 2's counts beside the store**: two counts of the same
  thing.

### Steps

| # | What | Where | Status |
|---|---|---|---|
| 1 | vm decision 25 and kernel decision 18 built | other repositories | done |
| 2 | `DylinkOptions.store`; build in it; owns flags, globals list, `release` out | `dylink.c`, `dylink.h` | done |
| 3 | Libraries and files on `wm_module_on_unused` | `os_dylink.c` | done |
| 4 | Tests as decision 2's, and a swap of a program that imports its memory; each rule broken on purpose fails | `test/test.c` | done |
| 5 | Boards: ESP32 with the card | board tests | done |

### Checks

- `tools/check.sh`, 68 checks in each of its three builds, also with
  `OS_HAS_MEMORY_ACCOUNTING=1` under AddressSanitizer (where decision 2's
  hole was). New: a program linked with `--import-memory`
  (`test/program_import.wasm`) swapped out in the library's work and
  back, ending with the library's count; on the interpreter alone, a
  process in a host's store released to its memory, built again on it;
  the process's records charged to the store and freed with it.
- Broken on purpose, one at a time (9): a library's or a file's module
  never freed, a file never closed, a library not told of its last
  instance, the loader building in a store of its own, records charged to
  none, an imported table outside the store, a process's own store never
  freed, a failed swap-in that frees the memory (kernel): each fails.
- `dylink.c` and `os_dylink.c`: 109 lines in, 193 out.
- ESP32 with the card, two runs in a row: every check passes (16); the
  first linked task 30236 bytes of heap, the second 27104 (29740 and
  26676 before: the store and the header before each allocation); linked
  from the card in 66 ms, back from swap in 56 ms; the free heap after
  shutdown the same after each run (250220).

## 4. A module says where its libraries are: runtime paths, and an extension

**Decided and built (2026-12-03).** The user: «делаем то с чем умеют все
работать желательно конечно находить файл если указан точный путь»;
then «нам надо как то ближе к стандарту двигаться но иметь возможность и
сделать по своему ток если реально нужно будет не сломав стандарты»; on
a path in an import's module: «давай сначала сделаем dylink но и от
нашего метода не откажемся ток я не хочу чтобы метод который не
используется занимал место в прошивке но и без define».

### Problem

A program could say which library it needs only by file name (decision
1), and the firmware said where every library is: the ones added by
bytes and one directory. Two programs could not bring two versions of
`libui.so`, and a program on the card could not bring its libraries
along.

### Decision

- **The convention's runtime paths** (`dylink.0`'s `RUNTIME_PATH`, what
  `wasm-ld -rpath` writes, as ELF's `DT_RUNPATH`):

  ```sh
  clang -pie app.o libui.so -Wl,-rpath,'$ORIGIN/lib'
  ```

  For each library a module needs, `dylink.c` looks in that module's
  runtime paths first: an absolute directory, or `$ORIGIN` (`$ORIGIN/lib`),
  the directory of the module itself: the program's for its libraries, a
  library's for its own. Then the library is found by its name, as the
  host has it. A file there that is not, or does not load, is passed
  over, as `ld.so` does. Every compiler that links with `wasm-ld` writes
  it (C and C++ `-Wl,-rpath`, Rust `-C link-arg`, Zig `addRPath`); Emscripten
  reads it the same way.
- **The host's places by name**, as a system's library directories:
  `os_dylink.c` finds a name among the libraries added by bytes (flash),
  then in the library directory; a path, as the file there.
- **Where a module is**: the program's path is the one its task was
  started by (`OsLoader.build` gets it: wasm-rtos decision 16;
  `DylinkOptions.path` here), NULL for a program given as bytes, whose
  `$ORIGIN` paths are passed over; a library's, the path it was found at.
  Back from swap and from a saved system the task has the same path, so
  the same files are found again.
- **Our extension, linked only when a host adds it**
  (`os_dylink_import_paths_add()`, `dylink_import_paths_add()` on the
  interpreter alone), as the engine's parts are (wasm-rtos-vm decisions
  29, 30): a function imported from a module whose name ends in `.so`
  names that library, a path (absolute, or from the importing module's
  directory) or a name:

  ```c
  __attribute__((import_module("lib/libui.so"), import_name("ui_draw")))
  int ui_draw(int x, int y);
  ```

  The host is asked first, as for every import: a native function of that
  module's name is the host's, and the library is not needed. The pointer
  that adds it is not `static`, as `wm_fast` and `wm_paging` are not, so
  that no compiler calls it straight: a build that never adds it has none
  of its code (on a Mac, -Os: 460 bytes). A program using it links only on
  wasm-rtos: the convention has libraries' functions come from `env`.
- `.` and `..` are never a library's name; a needed name is a file name
  or a path, never searched for with its directories.

### Why

- The standard part means what the convention says: another runtime
  links the same `.wasm`, and an import's module stays the name host
  functions and providers answer to.
- Each module says where its own libraries are, as ELF and Mach-O have
  it: a library brought along with its own dependencies finds them
  beside it, whoever needs it.
- The host gives places, not lists of libraries: a new library needs no
  line of firmware.
- A path given is one open; the search costs a failed look on the card for
  each place before the file (a few milliseconds on an SD card, once when
  a program is linked or comes back from swap).

### Instead

- **A section of our own with the paths** (`wasm-rtos.libraries`, written
  by a macro): built, then taken out once the convention's runtime paths
  were found to do the same with no agreement of ours.
- **The program's directory searched always**, as Windows does: not in
  the convention; a module that wants it says `-rpath '$ORIGIN'`.
- **A key of the kernel's `wasm-rtos.app` section**: ABI 1.9, for something
  only this loader reads.
- **A path for each library from the firmware**
  (`os_dylink_add_library_path`): neither ELF, Mach-O nor Windows has the
  system name files; the directory already does it.
- **Libraries in flash as files of a file system**: one way for all, but
  a board with flash only would carry a file system for them.
- **A program setting other programs' libraries (ABI 1.9) or opening
  libraries while it runs**: decision 1 left them for later.

### Steps

| # | What | Where | Status |
|---|---|---|---|
| 1 | `OsLoader.build` gets the program's path, set before the task is built | wasm-rtos (`os.h`, `os.c`, `task.c`) | done |
| 2 | Runtime paths, `$ORIGIN`, each module's location; the extension behind a pointer | `dylink.c`, `dylink.h` | done |
| 3 | The host's places by name; a path as the file | `os_dylink.c`, `os_dylink.h` | done |
| 4 | Tests | `test/` | done |
| 5 | Boards | board tests | |

### Checks

- `test/build.sh` builds, as any project would: `program_rpath.wasm`
  (`-rpath '$ORIGIN/lib'`), `program_rpath_absolute.wasm` (`-rpath /sd/x`),
  both linked with `library.so` and importing from `env`;
  `program_import_path.wasm` (`import_module("lib/library.so")`, nothing
  linked); `program_chain.wasm` needing `mid.so` (`-rpath '$ORIGIN/lib'`),
  which needs `dep.so` (`-rpath '$ORIGIN'`). The files built before are the
  same bytes.
- On a card in RAM: `$ORIGIN/lib` from the program's directory; an
  absolute runtime path; `mid.so` finding `dep.so` beside it; the import's
  module meaning nothing until the extension is added, then
  `lib/library.so` from the program's directory; no file where they say,
  each found by its name in the library directory; a program given as
  bytes, by the name; swapped out and back, the same file again; no
  library directory, runtime paths still found; and a native function of
  the import's module taken before the library, which is not opened. 11
  checks, 84 in all in each build (79 with UBSan, where code images are
  skipped).
- Broken on purpose: runtime paths not read (seven fail); the kernel
  giving no path (seven); a library's location not kept (the chain); the
  host not asked first by the extension (the native function).

## 5. A library gives what programs import from a module

**Decided and built (2026-12-03).** wasm-rtos decision 20 left it as the
next step after native tables: «уйти от define в пользу такого кода который
может как включаться в код так и подключаться через wasm». The user, on
going ahead: «короче делай вид 4».

### Problem

What a program imports from a module other than `env` (WASI's
`wasi_snapshot_preview1`, a board's `board`) the host gives, as native
functions: tables it adds (`os_import_add`). Each is code in the
firmware's flash. A host that would rather bring them as a `.wasm` (from
flash or from a card, as any library) had no way to: a program built
against WASI or a board's module imports from that module, not from a
library it needs.

### Decision

**The host names, for a module, the library that gives its functions:**

```c
static const DylinkProvider providers[] = {
    {"wasi_snapshot_preview1", "wasi.so"},
    {"board", "/sd/lib/board.so"},
};
os_dylink_set_providers(providers, 2);   /* dylink_set_providers on the interpreter alone */
```

- A function imported from a provider's module, that the host does not
  give, is the library's: the library is needed by the module importing
  it, found as any needed one is (added by bytes, the library directory, a
  path, the module's runtime paths), and its export of the function's name
  is linked to the import, as libraries' functions are.
- **The host is asked first**, as for every import: a native table with the
  function gives it, and the library is not needed for it. A host moves a
  module from firmware to `.wasm`, or back, by what it adds.
- **Each program has its own instance**, in its memory: the library reads
  the program's addresses as they are (`fd_write`'s `iovec`s), its state
  is the program's (file descriptors, a count), it swaps out and is saved
  with the program, and its module is parsed once for all (decision 2).
  Its own imports are the host's, as any library's.
- The table is the host's, in flash: nothing in RAM but its pointer and
  count. A build that never calls it has none of the code, as the
  extension of decision 4: one pointer, not `static`, set by either. On a
  Mac at -Os, a host adding the loader: the same bytes without it; 580
  bytes with it, 624 with both extensions.
- **For programs this loader builds (`dylink.0`).** A program linked
  without `-pie` places its data and table entries itself: nothing says
  where a library's may go.
- The convention links libraries' functions by name alone: a provider's
  export of the name is the same symbol as another library's of that name,
  as among libraries now.

### Why

- One way for what a program imports: from the firmware or from a `.wasm`,
  the program is the same file, built once, and does not know which.
- Nothing new in how libraries link: the provider is one more needed
  library, through what decisions 1–4 built (found, shared, swapped,
  saved).
- Data in flash, a call to add it: no flag, no RAM per module.

### Instead

- **A provider as a task of its own** (a service, reached by messages): for
  what all programs share (a file system on a card); wasm-rtos decision 20
  leaves it for later. A service cannot read a program's memory, so it
  does not fit what passes addresses.
- **The program linking with the library** (`clang -pie app.o wasi.so`):
  the program then imports from `env`, and is no longer the one built
  against WASI.
- **A provider added by bytes** (`os_import_add_module(module, bytes,
  size)`, as decision 20 first wrote it): the library already has three
  places (bytes, directory, path); a name says which.
- **The table in each process's options** (`DylinkOptions`): every build
  of the loader would carry the lines that fill it, called or not.

### Checks

- `test/build.sh` builds `console.so`, a library giving `console_write`
  that reads the program's text and hands its sum to the host
  (`test.out`), and `program_provider.wasm`, importing
  `console.console_write` and linked with nothing. The files built before
  are the same bytes.
- With no provider the program does not link; with `console` given by
  `console.so` (added by bytes) two programs link it, each with its own
  instance (its own count), and the library reads each one's text in its
  memory; a provider whose library is not there does not link; a native
  `console_write` the host adds is taken, and the missing library is not
  looked for. 6 checks, 90 in all in each build (85 with UBSan, where code
  images are skipped).
- Broken on purpose: providers not read (two fail); the host not asked
  first (the native function, here and in decision 4's checks).

## 6. A program with the C library, as compilers build it

**Decided and built (2026-12-03).** Found when a program built as any C
program is, with the WASI SDK, as a position-independent executable, did
not load. The user, on the order of work: «делай как считаешь
правильней».

### Problem

Every test so far was built with `-nostdlib`. A real one:

```sh
clang --target=wasm32-wasip1 -fPIC -Wl,-pie app.c -o app.wasm
```

needs `libc.so`, the WASI SDK's C library as a shared library (its
`libc.a` is not position-independent, so a position-independent program
cannot take it). Three things stopped `libc.so`:

1. Its second data segment is placed by an extended constant expression
   (`__memory_base` plus an offset), which the interpreter refused:
   wasm-rtos-vm decision 32.
2. It imports every WASI call; the ones the kernel does not answer
   should link to `ENOSYS`, made with the import's type, but the kernel's
   resolver for loaders did not know which module imports: wasm-rtos
   decision 16, "The importing module".
3. It takes the bounds of the stack and the heap by their addresses
   (`extern char __heap_base[]`), through `GOT.mem.__stack_low`,
   `__stack_high`, `__heap_base`, `__heap_end`, which no module defines:
   the linker defines them for a program, and here this process places
   them.

### Decision

- **`DylinkOptions.host` is a `DylinkHost`**: it gets the module importing
  (the kernel's `OsLoaderHost` has the same form), so a host can make a
  function of that import's type. Functions only, as before.
- **The linker's addresses through `GOT.mem`**: `__stack_low`,
  `__stack_high`, `__heap_base` and `__heap_end` are where this process
  put the stack and the heap, as the `env` globals of those names already
  were.
- With wasm-rtos-vm decision 32 and wasm-rtos decision 16, the program and
  `libc.so` link and run: `printf`, `malloc`, a file call answering
  `ENOSYS`, the exit code.

### Why

- The convention is for programs as compilers build them; `-nostdlib`
  tests hid three gaps that every C program meets.
- A host making functions for imports needs their types, and only the
  importing module has them.

### Instead

- **Our own position-independent `libc.a`**, built from wasi-libc's
  sources with `-fPIC`: a program would carry only the parts it uses. It
  stays open: every developer would need a sysroot of ours.

### What it costs on a board

`libc.so` is the whole C library: 672 KB as the SDK ships it, 204 KB of
it data, written into every program's memory when it is linked (a
"hello" program: 320 KB of linear memory). That fits a computer, not
an ESP32's 268 KB of heap or a Black Pill's 105 KB. On a board, a
position-independent program needs a C library built for it (above) or
none.

### Checks

- `test/runtime.c`: `runtime.so`, built with `-mextended-const`, with
  read-only and writable data (its second segment placed by an extended
  constant expression), taking `__heap_base` through `GOT.mem`, and calling
  `wasi_snapshot_preview1.fd_advise`, which the kernel does not answer:
  without WASI added it does not link; with it, `ENOSYS` and both
  segments' data (64).
- `test/libc.c`: `program_libc.wasm`, built by `test/build.sh` where the
  WASI SDK is, with the SDK's own `libc.so` read from `WASI_SYSROOT`:
  prints "hello from libc.so" through `printf` and `malloc`, `fopen`
  answers no file, exit code 7. CI installs the WASI SDK; without it the
  check says SKIP.
- Broken on purpose, each fails both checks: the interpreter without
  extended constant expressions, the kernel giving no module, no linker
  addresses through `GOT.mem`.
- 94 checks in each build (89 with UBSan).

## 7. The linker passes the process store to allocations

The linker passes the process store to its metadata reader, its path
builder and the routines that allocate records. A finder can build a
different process while looking for a library without changing the
owner of subsequent allocations in the outer process.

The optional import policy retains the attached provider descriptor.
The kernel adapter keeps its library and file registries with their
directory configuration.

The store-accounting test compares an ordinary build with one that
builds a second process from inside its finder. The outer store
retains the same charge in both cases.

## 8. A library's module in each engine

A process is built in its task's store, and a store belongs to an
engine (wasm-rtos-vm decision 66). The loader keeps, for each library
added by bytes and each open file, a list of modules, one in each
engine, loaded with `wm_module_load_in` in the engine of the store the
search is for. Processes of one engine share its module, as before;
a process of another engine gets a module of its own, and the
interpreter refuses to instantiate one engine's module in another's
store.

A file's image is one for its contents, whatever the engine: it is
opened by the first module that needs it and closed when the last
module reading it goes. A file replaced on the card is still matched by
its contents: new processes open the new contents, running ones keep
the image they were linked with until their modules go.

The search fails and reads "not found" in the engine it searches for,
so a library missing for one engine leaves the reasons of the others.

The test builds processes of the loader in stores of the default engine
and of a second one: one image read for both, a module each, the second
engine's shared by its two stores, a store of the default engine
refusing the second engine's module, the image kept while either
engine's module reads it and closed after the last, a replaced file,
a library missing for one engine, and a library added by bytes.
Loading into the default engine, an image per engine, or the reason
kept in the default engine each make it fail.

## 9. What a build found is held for that build

A library's module is freed when its last instance goes. A build that
fails after finding a library but before making its instance never made
one, so the module, and a file's image, stayed in the loader's cache:
a file replaced and failing again kept one slot each time, until no
library file could be opened.

Each build of the loader now holds what it finds, a bit for it in the
module's record; builds nest (a finder may build another process while
it looks), so a bit is a build's depth, at most 32. When a build ends,
its bit is cleared, and a module no process links and no build in
progress holds goes, with a file's image once no module reads it. A
module whose last instance goes while a build still holds it waits for
that build.

`dylink_build` builds a process in its program's engine: without a store
it makes one there (`wm_store_new_in`), and a store of another engine is
refused before any library is looked for
(`DYLINK_REASON_STORE_OF_OTHER_ENGINE`). Its failures keep their reason
in the engine of the process's store; the default engine's reasons are
what they were.

The test fails a build ten times after a library was found, each time
with new contents of its file, and once more by bytes, and checks that
nothing is left and the same build links once the missing library is
there. A build nested in another's search fails, or links and is freed,
while the outer build holds the module it found: the outer one links
it. A second engine's process gets its own store, its reasons and a
clean cache, and a store of the default engine is refused for it.
Removing the release, ignoring a nested build's hold, not waiting for a
build in progress, the engine check, the store's engine or the reasons'
engine each make it fail.

## 10. The files' code is linked only with a directory

Decisions 8 and 9 released a module and settled a build through the
file cache directly: closing a file's image and walking the cache were
reachable from every build, so a system that never sets a directory of
libraries linked the cache and the kernel's file system with it. On a
Black Pill board check that was 2,408 bytes of RAM (`fs_state`, 2,184;
`g_file_cache`, 224) and 112 bytes of flash, and the same RAM on an
ESP32.

`os_dylink_set_directory` sets, with the file finder, the two places
the files take part in: closing an image once no module reads it, and
settling what an ended build found in the cache. A build without a
directory calls neither, and none of the files' code nor the file
system is linked, as before decision 8.

Measured, `blackpill-os-nano` built from the same trees: flash 210,696
to 210,584 bytes, RAM 123,544 to 121,144 bytes, the RAM of the revisions
before these decisions; `fs_state`, `g_file_cache` and
`os_fs_image_close` are no longer in the firmware. `esp32dev-test-nano`:
455,612 to 455,488 bytes of flash, 34,444 to 32,044 bytes of RAM. The
test now checks a system with no directory first: a library not added
by bytes is missing and no file is opened. A directory that does not
set the settling of files makes the file tests fail.
