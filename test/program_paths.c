/*
 * A program that says where its library is (decision 4). As the convention
 * has it: linked with library.so, its runtime path given to the linker
 * (-rpath '$ORIGIN/lib' or -rpath /sd/x). With IMPORT_PATH, by our
 * extension instead: the import's module is the library's path, nothing
 * linked with it.
 */
#ifdef IMPORT_PATH
__attribute__((import_module(IMPORT_PATH), import_name("library_increment")))
#endif
extern int library_increment(void);

int app_main(void)
{
    library_increment();
    return library_increment();
}

/* The entry a spawned process starts at. */
void _start(void)
{
    app_main();
}
