#!/usr/bin/env bash
# Builds the test's program (clang -pie) and library (clang -shared), kept next to their sources.
set -euo pipefail
cd "$(dirname "$0")"
CC="${WASM_CC:-/opt/homebrew/opt/llvm/bin/clang}"
LD="${WASM_LD:-wasm-ld}"
pic=()
# grep without -q reads the whole help: with pipefail an early exit would count as no.
if "$LD" --help 2>&1 | grep -- '--experimental-pic' >/dev/null; then pic+=(--experimental-pic); fi
"$CC" --target=wasm32 -nostdlib -fPIC -O0 -c library.c -o library.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --shared --no-entry --unresolved-symbols=import-dynamic \
    --export=library_add --export=library_name --export=library_fill --export=library_apply \
    --export=library_increment --export=library_work --export=library_mark -o library.so library.o
"$CC" --target=wasm32 -nostdlib -fPIC -O0 -c program.c -o program.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --pie --no-entry --export=app_main --export=app_name_char \
    --export=app_struct --export=app_callback --export=app_counter --export=app_work_only --export=app_saved --export=_start \
    -o program.wasm program.o library.so
# The same program importing its memory, which the loader then makes (swaps out too: decision 3).
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --pie --no-entry --import-memory --export=app_main --export=app_name_char \
    --export=app_struct --export=app_callback --export=app_counter --export=app_work_only --export=app_saved --export=_start \
    -o program_import.wasm program.o library.so
# Programs that say where their library is (decision 4): runtime paths, relative to the program and absolute.
"$CC" --target=wasm32 -nostdlib -fPIC -O0 -c program_paths.c -o program_paths.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --pie --no-entry --export=app_main --export=_start -rpath '$ORIGIN/lib' \
    -o program_rpath.wasm program_paths.o library.so
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --pie --no-entry --export=app_main --export=_start -rpath /sd/x \
    -o program_rpath_absolute.wasm program_paths.o library.so
# ... and by our extension, the path as the import's module, linked with nothing.
"$CC" --target=wasm32 -nostdlib -fPIC -O0 -DIMPORT_PATH='"lib/library.so"' -c program_paths.c -o program_paths.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --pie --no-entry --unresolved-symbols=import-dynamic --export=app_main \
    --export=_start -o program_import_path.wasm program_paths.o
# A chain: the program's runtime path finds mid.so, mid.so's own ($ORIGIN, its directory) finds dep.so.
for part in 0 1 2; do "$CC" --target=wasm32 -nostdlib -fPIC -O0 -DCHAIN=$part -c chain.c -o chain$part.o; done
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --shared --no-entry --export=dep_value -o dep.so chain0.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --shared --no-entry --export=mid_value -rpath '$ORIGIN' -o mid.so chain1.o dep.so
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --pie --no-entry --export=app_main --export=_start -rpath '$ORIGIN/lib' \
    -o program_chain.wasm chain2.o mid.so
# A provider of the module "console" (decision 5), and a program importing from it, linked with nothing.
"$CC" --target=wasm32 -nostdlib -fPIC -O0 -DPROVIDER -c provider.c -o provider.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --shared --no-entry --unresolved-symbols=import-dynamic --export=console_write \
    -o console.so provider.o
"$CC" --target=wasm32 -nostdlib -fPIC -O0 -c provider.c -o program_provider.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --pie --no-entry --unresolved-symbols=import-dynamic --export=app_main \
    --export=_start -o program_provider.wasm program_provider.o
# What a C library built as a shared library asks of the loader (runtime.c): its second data segment placed by
# an extended constant expression, the heap's start through GOT.mem, a WASI call the kernel does not have.
"$CC" --target=wasm32 -nostdlib -fPIC -mextended-const -O0 -DRUNTIME -c runtime.c -o runtime.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --shared --no-entry --unresolved-symbols=import-dynamic --export=runtime_heap \
    --export=runtime_advise --export=runtime_value --export=runtime_data -o runtime.so runtime.o
"$CC" --target=wasm32 -nostdlib -fPIC -O0 -c runtime.c -o program_runtime.o
"$LD" -m wasm32 ${pic[@]+"${pic[@]}"} --pie --no-entry --export=app_main --export=_start -o program_runtime.wasm \
    program_runtime.o runtime.so
# A program with the WASI C library, as a position-independent executable: it needs the SDK's libc.so, which the
# test loads from the sysroot (WASI_SYSROOT).
SYSROOT="${WASI_SYSROOT:-/opt/homebrew/share/wasi-sysroot}"
if [ -f "$SYSROOT/lib/wasm32-wasip1/libc.so" ]; then
    "$CC" --target=wasm32-wasip1 --sysroot="$SYSROOT" -fPIC -O2 -Wl,-pie libc.c -o program_libc.wasm
fi
rm -f runtime.o program_runtime.o provider.o program_provider.o library.o program.o program_paths.o chain0.o chain1.o chain2.o
