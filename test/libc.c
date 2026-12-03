/*
 * A program built as any C program is, with the WASI C library, but as a
 * position-independent executable: clang --target=wasm32-wasip1 -fPIC
 * -Wl,-pie. The C library is libc.so then, a shared library of the WASI
 * SDK, linked when the program loads.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    char* name = malloc(16);
    FILE* missing;
    if (!name)
        return 1;
    strcpy(name, "libc.so");
    printf("hello from %s\n", name);
    free(name);
    /* With no file system mounted the file calls answer ENOSYS: no file. */
    missing = fopen("/none", "r");
    return missing ? 2 : 7;
}
