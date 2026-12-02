/*
 * A chain for decision 4: a program needs mid.so (-rpath '$ORIGIN/lib'), and
 * mid.so needs dep.so (-rpath '$ORIGIN'): each module's runtime path starts
 * from its own directory. CHAIN selects the part.
 */
#if CHAIN == 0
int dep_value(void) { return 30; }
#elif CHAIN == 1
extern int dep_value(void);
int mid_value(void) { return dep_value() + 12; }
#else
extern int mid_value(void);
int app_main(void) { return mid_value(); }
void _start(void) { app_main(); }
#endif
