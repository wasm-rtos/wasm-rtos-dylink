#!/usr/bin/env bash
# Builds and runs the test on the kernel and the interpreter next to this
# repository: KERNEL (default ../wasm-rtos) and VM (default its vm/), under
# AddressSanitizer and UndefinedBehaviorSanitizer, then ASan alone, with
# every memory paged, and with every byte of a task's store counted (the
# kernel's memory accounting); all that in each of the interpreter's loops.
set -uo pipefail
cd "$(dirname "$0")/.."
KERNEL="$(cd "${KERNEL:-../wasm-rtos}" && pwd)"
VM="$(cd "${VM:-$KERNEL/vm}" && pwd)"
rm -rf build && mkdir -p build
# Each part's include/ (the test also reads the kernel's own source/os_internal.h, and the interpreter's
# wm_internal.h for a second engine).
includes=(-I. -I"$KERNEL/include" -I"$KERNEL/hw/include" -I"$VM/include" -I"$KERNEL/source" -I"$VM/source")
fail=0
for loop in wm_loop_tape wm_loop_place; do
for mode in "-fsanitize=address,undefined" "-fsanitize=address" "-fsanitize=address -DWM_MEMORY_ALWAYS_PAGED=1" \
    "-fsanitize=address -DWM_STORE_BYTES=1"; do
    mode="$mode -DLOOP=$loop"
    # shellcheck disable=SC2086
    if ! cc -std=c11 -O1 -g $mode -w -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L "${includes[@]}" \
            test/test.c dylink.c os_dylink.c "$KERNEL"/source/*.c "$KERNEL"/hw/source/*.c "$VM"/source/wm_*.c -lm -o build/test 2>build/cc.txt; then
        echo "test:  FAIL (does not build: $(grep -m1 error build/cc.txt)) $mode"; fail=1; continue
    fi
    build/test >build/out.txt 2>&1 && echo "test:  ok ($(grep -c ^PASS build/out.txt) checks) $mode" ||
        { echo "test:  FAIL $mode"; grep -v ^PASS build/out.txt | head -20; fail=1; }
done
done
exit $fail
