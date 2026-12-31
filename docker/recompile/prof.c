/* writes the counters again and again: neither the race nor the game ends in a way that would do it (no headers here).
 * To a second file first, then renamed, so there is always one complete file. */
typedef unsigned long u64;
int usleep(unsigned); char *getenv(const char *); int pthread_create(long *, const void *, void *(*)(void *), void *);
int rename(const char *, const char *); int snprintf(char *, u64, const char *, ...);
int __llvm_profile_write_file(void); void __llvm_profile_set_filename(const char *);
__attribute__((visibility("hidden"))) int atexit(void (*f)(void)) { (void)f; return 0; }
static char tmp[512];
static void *w(void *a)
{
    const char *e = getenv("RECOMP_PROF_MS"); unsigned ms = 0; for (; e && *e; e++) ms = ms * 10 + (unsigned)(*e - '0');
    for (;;) { usleep((ms ? ms : 20000) * 1000); if (!__llvm_profile_write_file()) rename(tmp, a); }
    return a;
}
__attribute__((constructor)) static void s(void)
{
    char *f = getenv("RECOMP_PROF"); long t; if (!f) return;
    snprintf(tmp, sizeof tmp, "%s.part", f); __llvm_profile_set_filename(tmp); pthread_create(&t, 0, w, f);
}
