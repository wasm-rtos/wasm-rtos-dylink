/*
 * A provider (decision 5). With PROVIDER: a library that gives the functions
 * programs import from the module "console", reading their text in their
 * own memory and handing what it read to the host. Without: a program that
 * imports from "console" and is linked with nothing.
 */
#ifdef PROVIDER
__attribute__((import_module("test"), import_name("out"))) extern void out(int value);

/* Each program has its own instance, so its own count. */
static int g_calls;

int console_write(const char* text, int length)
{
    int sum = 0;
    for (int i = 0; i < length; ++i)
        sum += text[i];
    out(sum);
    return ++g_calls;
}
#else
__attribute__((import_module("console"), import_name("console_write"))) extern int console_write(const char* text,
                                                                                                  int length);

int app_main(void)
{
    console_write("hi", 2);
    return console_write("abc", 3);
}

/* The entry a spawned process starts at. */
void _start(void)
{
    app_main();
}
#endif
