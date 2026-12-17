/* Minimal newlib hooks for the bench (malloc via _sbrk for _dtoa_r in
   float printf; everything else is unused). */
#include <errno.h>
#include <stddef.h>
#include <sys/stat.h>

extern char __heap_start[];
static char *heap_end;

void *_sbrk(ptrdiff_t incr) {
  if (!heap_end) heap_end = __heap_start;
  char *prev = heap_end;
  heap_end += incr;
  return prev;
}
int _write(int fd, const void *buf, size_t n) { (void)fd; (void)buf; return (int)n; }
int _read(int fd, void *buf, size_t n) { (void)fd; (void)buf; (void)n; return 0; }
int _close(int fd) { (void)fd; return -1; }
int _fstat(int fd, struct stat *st) { (void)fd; st->st_mode = S_IFCHR; return 0; }
int _isatty(int fd) { (void)fd; return 1; }
int _lseek(int fd, int off, int whence) { (void)fd; (void)off; (void)whence; return 0; }
int _getpid(void) { return 1; }
int _kill(int pid, int sig) { (void)pid; (void)sig; errno = EINVAL; return -1; }
void _exit(int code) { (void)code; for (;;) __asm__ volatile("ebreak"); }
void abort(void) { for (;;) __asm__ volatile("ebreak"); }

/* ESP toolchain newlib is built with dynamic reentrancy. */
#include <reent.h>
static struct _reent bench_reent = _REENT_INIT(bench_reent);
struct _reent *__getreent(void) { return &bench_reent; }

/* C++ runtime: static destructors registration + single-threaded pthread
   stand-ins for libstdc++ (guards, eh globals). */
void *__dso_handle = 0;
#include <pthread.h>
int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) { (void)m; (void)a; return 0; }
int pthread_mutex_destroy(pthread_mutex_t *m) { (void)m; return 0; }
int pthread_mutex_lock(pthread_mutex_t *m) { (void)m; return 0; }
int pthread_mutex_unlock(pthread_mutex_t *m) { (void)m; return 0; }
int pthread_mutexattr_init(pthread_mutexattr_t *a) { (void)a; return 0; }
int pthread_mutexattr_destroy(pthread_mutexattr_t *a) { (void)a; return 0; }
int pthread_mutexattr_settype(pthread_mutexattr_t *a, int t) { (void)a; (void)t; return 0; }
int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) { (void)c; (void)a; return 0; }
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { (void)c; (void)m; return 0; }
int pthread_cond_broadcast(pthread_cond_t *c) { (void)c; return 0; }
static void *bench_tls[8];
int pthread_key_create(pthread_key_t *k, void (*d)(void *)) {
  static int next = 0;
  (void)d;
  *k = (pthread_key_t)next++;
  return 0;
}
void *pthread_getspecific(pthread_key_t k) { return bench_tls[(unsigned)k & 7]; }
int pthread_setspecific(pthread_key_t k, const void *v) { bench_tls[(unsigned)k & 7] = (void *)v; return 0; }
int pthread_once(pthread_once_t *o, void (*f)(void)) {
  if (!o->init_executed) {
    o->init_executed = 1;
    f();
  }
  return 0;
}
