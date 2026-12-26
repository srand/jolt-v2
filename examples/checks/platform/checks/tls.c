/* The source of a check (cc.compiles): does the compiler have C11's
   thread-local storage? */
static _Thread_local int counter;

int next(void) { return ++counter; }
