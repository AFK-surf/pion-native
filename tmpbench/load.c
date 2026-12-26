// The clients, and the numbers. Everything stays on 127.0.0.1. README.md explains the line it prints.
// load <port> <connections> <seconds> <server cpus> <client cpus> <client threads> -- <server> <arguments...>
#include "sys.h"

#include <sched.h>
#include <sys/resource.h>
#include <signal.h>
#include <sys/wait.h>
enum { M = 64 };
static atomic_int phase, answered, held; // held: who was answered once waits until everybody was
static _Atomic int64_t t_half, t_all;
static int port, conns, nthr;
static cpu_set_t ccpu;
static pid_t srvpid;
typedef struct {
  int n;
  uint64_t done;
  uint32_t *lat;
  uint64_t nlat;
  int ep;
  int *fds;
  int64_t *t0;
  uint32_t *cnt; // answers of each while it was measured
  int lost; // DRAIN: so many were never answered
  uint32_t tn[100], tm[100]; // HOG: for each tenth of a second the answers and the slowest
  char *seen, *got, *mute; // mute: answered once, then it says nothing more (HOT)
} th;
static void cpus(const char *s, cpu_set_t *c) {
  CPU_ZERO(c);
  char *d = strdup(s);
  for (char *p = strtok(d, ","); p; p = strtok(0, ",")) CPU_SET(atoi(p), c);
  free(d);
}
static _Atomic int64_t t_on;
static th *T0;
static void *client(void *v) {
  th *t = v;
  sched_setaffinity(0, sizeof ccpu, &ccpu);
  struct epoll_event ev[256];
  char b[M];
  memset(b, 'x', M);
  uint64_t cap = 1 << 21;
  t->lat = malloc(cap * 4);
  for (int i = 0; i < t->n; i++) {
    t->t0[i] = now_ns();
    if (write(t->fds[i], b, M) != M) DIE("write");
  }
  // RATE: requests a second of all threads together; answered connections wait
  // their turn in a ring.
  double rate = getenv("RATE") ? atof(getenv("RATE")) / nthr : 0;
  int *q = calloc((size_t)conns + 1, 4);
  // THINK: so many us between an answer and that client's next request
  int64_t think = getenv("THINK") ? atoll(getenv("THINK")) * 1000 : 0, *due = calloc((size_t)conns + 1, 8);
  int qh = 0, ql = 0;
  int64_t next = now_ns();
  int was = atomic_load(&held), hog = getenv("HOG") && t == T0, hogged = 0;
  while (atomic_load(&phase) < 2) {
    int k = epoll_wait(t->ep, ev, 256, ql ? 0 : 100);
    int on = atomic_load(&phase) == 1;
    if (was && !atomic_load(&held)) {
      was = 0;
      next = now_ns();
      for (int i = 0; i < t->n; i++) {
        if (t->seen[i] != 2) continue;
        t->seen[i] = 1;
        if (t->mute[i]) continue;
        if (rate || think) {
          due[(qh + ql) % (conns + 1)] = now_ns();
          q[(qh + ql++) % (conns + 1)] = i;
          continue;
        }
        t->t0[i] = now_ns();
        if (write(t->fds[i], b, M) != M) DIE("write");
      }
    }
    for (int j = 0; j < k; j++) {
      int i = ev[j].data.fd;
      ssize_t n = read(t->fds[i], b, M);
      if (n != M) {
        fprintf(stderr, "short %zd %s\n", n, strerror(errno));
        kill(srvpid, SIGKILL);
        exit(1);
      }
      int64_t now = now_ns();
      if (!t->seen[i]) {
        t->seen[i] = 1;
        int a = atomic_fetch_add(&answered, 1) + 1;
        if (a == conns / 2) atomic_store(&t_half, now);
        if (a == conns) atomic_store(&t_all, now);
        if (was) {
          t->seen[i] = 2;
          continue;
        }
      }
      if (on) t->got[i] = 1, t->cnt[i]++;
      if (on) {
        int64_t x = (now - atomic_load(&t_on)) / 100000000;
        uint32_t w = (uint32_t)((now - t->t0[i]) / 1000);
        if (x >= 0 && x < 100) { t->tn[x]++; if (w > t->tm[x]) t->tm[x] = w; }
      }
      if (on) t->lat[t->done++ & (cap - 1)] = (uint32_t)(now - t->t0[i]);
      if (rate || think) {
        due[(qh + ql) % (conns + 1)] = now + think;
        q[(qh + ql++) % (conns + 1)] = i;
        continue;
      }
      t->t0[i] = now;
      b[0] = hogged == 1 ? 'H' : 'x';
      if (hogged == 1) hogged = 2;
      if (write(t->fds[i], b, M) != M) DIE("write");
      b[0] = 'x';
    }
    if (on && hog && !hogged && now_ns() - atomic_load(&t_on) > 1000000000) hogged = 1;
    int64_t now = now_ns();
    while (think && !was && ql && due[qh] <= now) {
      int i = q[qh];
      qh = (qh + 1) % (conns + 1);
      ql--;
      t->t0[i] = now_ns();
      if (write(t->fds[i], b, M) != M) DIE("write");
    }
    if (rate && !was) {
      if (next < now - 5000000) next = now - 5000000;
      while (ql && next <= now) {
        int i = q[qh];
        qh = (qh + 1) % (conns + 1);
        ql--;
        next += (int64_t)(1e9 / rate);
        t->t0[i] = now_ns();
        if (write(t->fds[i], b, M) != M) DIE("write");
      }
    }
  }
  if (getenv("DRAIN")) { // each still waits for one answer
    t->lost = t->n;
    for (int64_t end = now_ns() + 15000000000; t->lost && now_ns() < end;) {
      int k = epoll_wait(t->ep, ev, 256, 100);
      for (int j = 0; j < k; j++) if (read(t->fds[ev[j].data.fd], b, M) == M) t->lost--;
    }
  }
  t->nlat = t->done < cap ? t->done : cap;
  return 0;
}
static th *T;
static void *late(void *v) {
  sched_setaffinity(0, sizeof ccpu, &ccpu);
  struct sockaddr_in in = {
      .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  char b[M];
  memset(b, 'x', M);
  int one = 1;
  for (int i = atoi(getenv("BASE")) + (int)(long)v; i < conns; i += 3) {
    th *x = &T[i % nthr];
    int k = i / nthr, s = socket(AF_INET, SOCK_STREAM, 0);
    x->t0[k] = now_ns();
    if (s < 0 || connect(s, (void *)&in, sizeof in)) DIE("late");
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    x->fds[k] = s;
    struct epoll_event e = {.events = EPOLLIN, .data.fd = k};
    epoll_ctl(x->ep, EPOLL_CTL_ADD, s, &e);
    if (write(s, b, M) != M) DIE("write");
  }
  return 0;
}
// NEW: so many new clients come each ms from when all others were answered once; each asks once, gets its answer and is gone
enum { NEWROOM = 20000 };
static struct { uint32_t *lat; uint64_t n, made, lost; } W;
static void *newcomers(void *v) {
  (void)v;
  sched_setaffinity(0, sizeof ccpu, &ccpu);
  int per = atoi(getenv("NEW")), ports = getenv("PORTS") ? atoi(getenv("PORTS")) : 1, ep = epoll_create1(0), one = 1, open = 0, nth = 0;
  static int64_t t0[65536];
  struct linger gone = {1, 0};
  char b[M];
  memset(b, 'n', M);
  W.lat = malloc((1 << 21) * 4);
  struct epoll_event ev[256];
  while (atomic_load(&answered) < conns) usleep(1000);
  int64_t from = now_ns(), want = 0, came = 0;
  while (atomic_load(&phase) < 2) {
    int on = atomic_load(&phase) == 1;
    int64_t now = now_ns();
    want = (now - from) / 1000000 * per;
    if (want - came > 10 * per) came = want - 10 * per; // what did not fit is not made up for
    for (int k = 0; k < per && came < want && open < NEWROOM; k++, came++) {
      int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
      if (s < 0 || s >= 65536) { if (s >= 0) close(s); W.lost += on; continue; }
      struct sockaddr_in in = {.sin_family = AF_INET, .sin_port = htons((uint16_t)(port + nth % ports)), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
      struct sockaddr_in me = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK + 256 + (unsigned)(nth++ % 64))};
      setsockopt(s, SOL_SOCKET, SO_LINGER, &gone, sizeof gone);
      setsockopt(s, IPPROTO_IP, 24 /* IP_BIND_ADDRESS_NO_PORT */, &one, sizeof one);
      if (bind(s, (void *)&me, sizeof me)) DIE("bind");
      t0[s] = now_ns();
      if (connect(s, (void *)&in, sizeof in) && errno != EINPROGRESS) { close(s); W.lost += on; continue; }
      struct epoll_event e = {.events = write(s, b, M) == M ? EPOLLIN : EPOLLOUT, .data.fd = s};
      epoll_ctl(ep, EPOLL_CTL_ADD, s, &e);
      open++;
      W.made += on;
    }
    int k = epoll_wait(ep, ev, 256, came < want ? 0 : 1);
    now = now_ns();
    for (int j = 0; j < k; j++) {
      int s = ev[j].data.fd;
      if (!(ev[j].events & (EPOLLERR | EPOLLHUP)) && ev[j].events & EPOLLOUT) {
        struct epoll_event e = {.events = EPOLLIN, .data.fd = s};
        if (write(s, b, M) == M) { epoll_ctl(ep, EPOLL_CTL_MOD, s, &e); continue; }
      } else if (read(s, b, M) == M) {
        if (on && W.n < 1 << 21) W.lat[W.n++] = (uint32_t)((now - t0[s]) / 1000);
        close(s);
        open--;
        continue;
      }
      close(s);
      open--;
      W.lost += on;
    }
  }
  return 0;
}
static double stat_of(const char *file, const char *pre, const char *name) {
  char a[8192], b[8192];
  FILE *f = fopen(file, "r");
  double r = -1;
  size_t pl = strlen(pre);
  while (f && fgets(a, sizeof a, f) && fgets(b, sizeof b, f))
    if (!strncmp(a, pre, pl) && a[pl] == ':') {
      char *x, *y, *p = strtok_r(a, " \n", &x), *q = strtok_r(b, " \n", &y);
      while (p && q) {
        if (!strcmp(p, name)) r = atof(q);
        p = strtok_r(0, " \n", &x);
        q = strtok_r(0, " \n", &y);
      }
    }
  if (f) fclose(f);
  return r;
}
static void net(double *o) {
  o[0] = stat_of("/proc/net/snmp", "Tcp", "OutSegs");
  o[1] = stat_of("/proc/net/netstat", "TcpExt", "DelayedACKs");
  o[2] = stat_of("/proc/net/netstat", "TcpExt", "TCPPureAcks");
}
static int cmp(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return x < y ? -1 : x > y;
}
int64_t cpu_ns(clockid_t c) {
  struct timespec t;
  if (clock_gettime(c, &t)) return 0;
  return t.tv_sec * 1000000000LL + t.tv_nsec;
}
static long proc_of(int pid, const char *k) {
  char f[64], l[256];
  snprintf(f, sizeof f, "/proc/%d/status", pid);
  FILE *x = fopen(f, "r");
  long r = -1;
  while (x && fgets(l, sizeof l, x))
    if (!strncmp(l, k, strlen(k))) r = atol(l + strlen(k));
  if (x) fclose(x);
  return r;
}
#include <dirent.h>
// processor time of each thread of the server, in ticks; the share of the busiest one says how the work was spread
static int threads_of(int pid, long *id, long *used, int max) {
  char d[64], f[400], l[600];
  snprintf(d, sizeof d, "/proc/%d/task", pid);
  DIR *x = opendir(d);
  int n = 0;
  for (struct dirent *e; x && n < max && (e = readdir(x));) {
    if (e->d_name[0] == '.') continue;
    snprintf(f, sizeof f, "%s/%s/stat", d, e->d_name);
    FILE *y = fopen(f, "r");
    if (y && fgets(l, sizeof l, y)) {
      char *q = strrchr(l, ')');
      long a = 0, b = 0;
      if (q && sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &a, &b) == 2) id[n] = atol(e->d_name), used[n++] = a + b;
    }
    if (y) fclose(y);
  }
  if (x) closedir(x);
  return n;
}
static int switches_of(int pid, long *id, long *used, int max) { // how often each thread went to sleep
  char d[64], f[400], l[256];
  snprintf(d, sizeof d, "/proc/%d/task", pid);
  DIR *x = opendir(d);
  int n = 0;
  for (struct dirent *e; x && n < max && (e = readdir(x));) {
    if (e->d_name[0] == '.') continue;
    snprintf(f, sizeof f, "%s/%s/status", d, e->d_name);
    FILE *y = fopen(f, "r");
    if (y && fgets(l, sizeof l, y) && strstr(l, "iou-")) { // a thread of the kernel's for io_uring
      fclose(y);
      continue;
    }
    while (y && fgets(l, sizeof l, y))
      if (!strncmp(l, "voluntary_ctxt_switches:", 24)) id[n] = atol(e->d_name), used[n++] = atol(l + 24);
    if (y) fclose(y);
  }
  if (x) closedir(x);
  return n;
}
int main(int c, char **v) {
  if (c < 9) return 2;
  port = atoi(v[1]);
  conns = atoi(v[2]);
  double secs = atof(v[3]);
  nthr = atoi(v[6]);
  if (nthr > conns) nthr = conns;
  cpus(v[5], &ccpu);
  signal(SIGPIPE, SIG_IGN);
  int pp[2];
  if (pipe(pp)) DIE("pipe");
  pid_t pid = fork();
  if (!pid) {
    cpu_set_t s;
    cpus(v[4], &s);
    sched_setaffinity(0, sizeof s, &s);
    char x;
    close(pp[1]);
    if (read(pp[0], &x, 1) < 0) _exit(1);
    close(pp[0]);
    {
      int z = open("/dev/null", O_WRONLY);
      dup2(z, 1);
    }
    execv(v[8], v + 8);
    _exit(127);
  }
  srvpid = pid;
  close(pp[0]);
  if (write(pp[1], "x", 1) != 1) DIE("pipe");
  close(pp[1]);
  struct sockaddr_in in = {
      .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  th *t = calloc((size_t)nthr, sizeof *t);
  int one = 1;
  for (int i = 0; i < nthr; i++) {
    t[i].fds = calloc((size_t)conns, 4);
    t[i].t0 = calloc((size_t)conns, 8);
    t[i].seen = calloc((size_t)conns, 1);
    t[i].got = calloc((size_t)conns, 1);
    t[i].cnt = calloc((size_t)conns, 4);
    t[i].mute = calloc((size_t)conns, 1);
    t[i].ep = epoll_create1(0);
  }
  int64_t conn0 = 0;
  int early = getenv("BASE") ? atoi(getenv("BASE")) : conns;
  for (int i = 0; i < early; i++) {
    if (i == 1) conn0 = now_ns();
    int s, tries = 0;
    for (;;) {
      s = socket(AF_INET, SOCK_STREAM, 0);
      if (s < 0) DIE("socket");
      if (conns > 20000) { // the ports of one address do not suffice
        struct sockaddr_in me = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK + 1 + (unsigned)(i / 20000))};
        setsockopt(s, IPPROTO_IP, 24 /* IP_BIND_ADDRESS_NO_PORT */, &one, sizeof one);
        if (bind(s, (void *)&me, sizeof me)) DIE("bind");
      }
      if (!connect(s, (void *)&in, sizeof in)) break;
      close(s);
      if (++tries > 500) DIE("connect");
      usleep(10000);
    }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    th *x = &t[i % nthr];
    x->fds[x->n] = s;
    struct epoll_event e = {.events = EPOLLIN, .data.fd = x->n++};
    epoll_ctl(x->ep, EPOLL_CTL_ADD, s, &e);
  }
  if (getenv("HOT") && atoi(getenv("HOT")) == 3) { // any half of them, drawn by SEED
    srand48(getenv("SEED") ? atol(getenv("SEED")) : 1);
    for (int i = 0, left = conns / 2; i < conns; i++) {
      int on = drand48() * (conns - i) < left;
      left -= on;
      t[i % nthr].mute[i / nthr] = !on;
    }
    fprintf(stderr, "HOT 0 at random, of %d\n", conns / 2);
  } else if (getenv("HOT")) { // only those go on talking that one thread of the server has
    usleep(300000);
    static long id[256], was[256];
    int kn = switches_of(pid, id, was, 256), *at = calloc((size_t)conns, 4), have[256] = {0};
    char b[M];
    memset(b, 'x', M);
    for (int i = 0; atoi(getenv("HOT")) == 1 && i < conns; i++) { // 2: a thread for each, any half will do
      int s = t[i % nthr].fds[i / nthr];
      int best = 0;
      for (int again = 0, one = 0; !one && again < 8; again++) { // until exactly one thread was awake for it
        if (write(s, b, M) != M || recv(s, b, M, MSG_WAITALL) != M) DIE("probe");
        usleep(30);
        static long id1[256], is[256];
        int k = switches_of(pid, id1, is, 256), many = 0;
        long most = 0;
        if (k != kn) DIE("threads changed");
        for (int j = 0; j < k; j++) {
          if (is[j] > was[j]) many++;
          if (is[j] - was[j] > most) most = is[j] - was[j], best = j;
          was[j] = is[j];
        }
        one = many == 1;
      }
      at[i] = best;
      have[best]++;
    }
    int busy = 0, hot = 0;
    for (int j = 0; j < kn; j++)
      if (have[j] > have[busy]) busy = j;
    // half of them talk for every server: where one thread has fewer (a thread for each), others make up for it
    int on_it = 0, of = conns / 2;
    for (int i = 0; i < conns; i++) {
      int on = at[i] == busy && hot < of;
      hot += on;
      t[i % nthr].mute[i / nthr] = !on;
    }
    on_it = hot;
    for (int i = 0; i < conns && hot < of; i++)
      if (t[i % nthr].mute[i / nthr]) t[i % nthr].mute[i / nthr] = 0, hot++;
    fprintf(stderr, "HOT %d on one thread, of %d\n", on_it, hot);
  }
  int base = getenv("BASE") ? atoi(getenv("BASE")) : 0;
  int64_t begin = now_ns();
  fprintf(stderr, "BEGIN %.1f connect %.1f\n", begin / 1e6, (begin - conn0) / 1e6);
  int hold = getenv("HOLD") ? atoi(getenv("HOLD")) : 0;
  atomic_store(&held, hold > 0);
  pthread_t p[64];
  T0 = t;
  for (int i = 0; i < nthr; i++) pthread_create(&p[i], 0, client, &t[i]);
  pthread_t q[3];
  if (base) {
    usleep(200000);
    begin = now_ns();
    T = t;
    for (long i = 0; i < 3; i++) pthread_create(&q[i], 0, late, (void *)i);
  }
  pthread_t w;
  if (getenv("NEW")) pthread_create(&w, 0, newcomers, 0);
  for (; hold > 0 && atomic_load(&answered) < conns; hold -= 10) usleep(10000);
  atomic_store(&held, 0);
  usleep(getenv("WARM") ? atoi(getenv("WARM")) * 1000 : 300000);
  clockid_t ck;
  if (clock_getcpuclockid(pid, &ck)) DIE("clock");
  int64_t w0 = now_ns(), c0 = cpu_ns(ck);
  double n0[3], n1[3];
  static long i0[256], u0[256], i1[256], u1[256];
  struct rusage r0, r1;
  getrusage(RUSAGE_SELF, &r0);
  int k0 = threads_of(pid, i0, u0, 256);
  net(n0);
  int came = atomic_load(&answered);
  atomic_store(&t_on, now_ns());
  atomic_store(&phase, 1);
  usleep((useconds_t)(secs * 1e6));
  atomic_store(&phase, 2);
  int64_t w1 = now_ns(), c1 = cpu_ns(ck);
  getrusage(RUSAGE_SELF, &r1);
  int k1 = threads_of(pid, i1, u1, 256);
  long most = 0, sum = 0;
  for (int i = 0; i < k1; i++) {
    for (int j = 0; j < k0; j++)
      if (i0[j] == i1[i]) u1[i] -= u0[j];
    sum += u1[i];
    if (u1[i] > most) most = u1[i];
  }
  net(n1);
  uint64_t done = 0, nl = 0;
  int none = conns;
  for (int i = 0; i < nthr; i++) {
    pthread_join(p[i], 0);
    done += t[i].done;
    for (int j = 0; j < conns; j++) none -= t[i].got[j];
    nl += t[i].nlat;
  }
  uint32_t *all = malloc((nl + 1) * 4);
  uint64_t k = 0;
  for (int i = 0; i < nthr; i++) {
    memcpy(all + k, t[i].lat, t[i].nlat * 4);
    k += t[i].nlat;
  }
  qsort(all, nl, 4, cmp);
  int64_t stuck = 0; // the oldest question without an answer at the end
  for (int i = 0; i < nthr; i++) for (int j = 0; j < t[i].n; j++) if (w1 - t[i].t0[j] > stuck) stuck = w1 - t[i].t0[j];
  uint32_t *each = malloc((size_t)conns * 4 + 4);
  int ne = 0;
  for (int i = 0; i < nthr; i++)
    for (int j = 0; j < t[i].n; j++) each[ne++] = t[i].cnt[j];
  qsort(each, (size_t)ne, 4, cmp);
  int lost = 0;
  double mean = 0;
  for (uint64_t i = 0; i < nl; i++) mean += (double)all[i] / nl;
  for (int i = 0; i < nthr; i++) lost += t[i].lost;
  if (getenv("HOG")) {
    fprintf(stderr, "HOT tl");
    for (int x = 0; x < (int)(secs * 10); x++) {
      unsigned n = 0, m = 0;
      for (int i = 0; i < nthr; i++) { n += t[i].tn[x]; if (t[i].tm[x] > m) m = t[i].tm[x]; }
      fprintf(stderr, " %u:%u", n, m / 1000);
    }
    fprintf(stderr, "\n");
  }
  uint64_t top = 0;
  for (int i = ne - ne / 10; i < ne; i++) top += each[i];
  long rss = proc_of(pid, "VmRSS:"), pte = proc_of(pid, "VmPTE:"), nt = proc_of(pid, "Threads:");
  int st;
  int dead = waitpid(pid, &st, WNOHANG);
  kill(pid, SIGKILL);
  if (!dead) waitpid(pid, &st, 0);
  if (dead || !done) {
    fprintf(stderr, "server died or did nothing\n");
    return 1;
  }
  printf("rps %.0f p50us %.0f p99us %.0f cpu%% %.0f ns/req %.0f segs/req %.2f "
         "delack/req %.3f rssK %ld pteK %ld thr %ld "
         "half %.0f all %.0f in %d none %d maxus %.0f most%% %.0f top10%% %.1f lost %d least %u med %u avgus %.0f p80us %.0f p90us %.0f p95us %.0f stuckus %.0f cw/req %.4f",
         done / ((w1 - w0) / 1e9), all[nl / 2] / 1e3, all[nl * 99 / 100] / 1e3, 100.0 * (c1 - c0) / (w1 - w0),
         (double)(c1 - c0) / done, (n1[0] - n0[0]) / done, (n1[1] - n0[1]) / done, rss, pte, nt,
         t_half ? (t_half - begin) / 1e6 : -1, t_all ? (t_all - begin) / 1e6 : -1, came, none, nl ? all[nl - 1] / 1e3 : -1, sum ? 100.0 * most / sum : -1, 100.0 * top / done, lost, each[0], each[ne / 2], mean / 1e3, all[nl * 80 / 100] / 1e3, all[nl * 90 / 100] / 1e3, all[nl * 95 / 100] / 1e3, stuck / 1e3, (double)(r1.ru_nvcsw - r0.ru_nvcsw) / done);
  if (getenv("NEW")) {
    pthread_join(w, 0);
    qsort(W.lat, W.n, 4, cmp);
    printf(" new/s %.0f made/s %.0f newp50 %u newp99 %u newmax %u newlost %lu", W.n / secs, W.made / secs, W.n ? W.lat[W.n / 2] : 0, W.n ? W.lat[W.n * 99 / 100] : 0, W.n ? W.lat[W.n - 1] : 0, (unsigned long)W.lost);
  }
  printf("\n");
  return 0;
}
