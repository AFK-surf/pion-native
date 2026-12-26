#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
static void *f(void *p) { volatile long *x = p; for (;;) ++*x; }
static long x[256][16];
int main(int c, char **v) { pthread_t t; int n = atoi(v[1]); (void)c; for (int i = 0; i < n; i++) pthread_create(&t, 0, f, x[i]); pause(); }
