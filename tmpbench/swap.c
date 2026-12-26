// Eight films read at a time, by a program that changes every few seconds between "one thread makes each picture" and "as
// many threads as the rule says", so that both have the same machine, the same minute and the same films.
//
// swap FILM CORES AWAY COUNTED ROUNDS: eight readers of the film, each on a thread of its own, from different places on and
//   from the beginning again at its end. A round is one, rule, rule, one, the next round the other way about; of each part
//   AWAY seconds are thrown away and COUNTED seconds count. CORES: the rule believes in so many processors; 0: in those of
//   the machine. One line of JSON for each part.
// swap FILM CORES short PICTURES ONE: a whole program that reads so many pictures of each of the eight and ends.
//
// Built from the bridge as the pull request has it, with three lines of it changed (`build.sh`).
#define _GNU_SOURCE
#include <stdint.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
static _Atomic int g_one;      // each picture by one thread
static int g_cores;            // what the rule believes; 0: the machine's
static int64_t g_by[8];        // pictures that the crew was asked for, by the number of threads they got (under its lock)
#include "pion_ffmpeg.c"

#define FILMS 8
#define MOST_STAMPS 200000
static const char *g_film;
static int g_pictures;
static _Atomic int g_stop;
static _Atomic int g_given[FILMS];
static double *g_at[FILMS]; // when each picture was there, in ms; the first entry is the beginning

static double wall(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

typedef struct mark {
    double at, user, system, busy, steal; // ms; the last two of the whole machine
    int64_t faults, by[8];
} mark_t;

static mark_t mark(void) {
    mark_t m = {0};
    struct rusage u;
    unsigned long long v[8] = {0};
    FILE *f = fopen("/proc/stat", "r");
    if (f == NULL || fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7) != 8) {
        exit(2);
    }
    fclose(f);
    getrusage(RUSAGE_SELF, &u);
    m.at = wall();
    m.user = u.ru_utime.tv_sec * 1e3 + u.ru_utime.tv_usec / 1e3;
    m.system = u.ru_stime.tv_sec * 1e3 + u.ru_stime.tv_usec / 1e3;
    m.faults = u.ru_minflt;
    const double tick = 1e3 / (double)sysconf(_SC_CLK_TCK);
    m.busy = (double)(v[0] + v[1] + v[2] + v[5] + v[6]) * tick;
    m.steal = (double)v[7] * tick;
    for (int i = 0; i < 8; i++) {
        m.by[i] = __atomic_load_n(&g_by[i], __ATOMIC_RELAXED);
    }
    return m;
}

static void *film(void *arg) {
    const int me = (int)(intptr_t)arg;
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0}, info[9];
    uint64_t sum = 0;
    cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    cfg[PION_FFMPEG_RCFG_TO_SDR] = 1;
    int64_t h = pion_ffmpeg_reader_open(g_film, (int64_t)strlen(g_film), cfg);
    if (h < 0 || (g_pictures == 0 && me > 0 && pion_ffmpeg_reader_seek(h, me * INT64_C(600000)) != 0)) {
        printf("not opened: %d\n", (int)h);
        exit(1);
    }
    int n = 0;
    while (!g_stop && (g_pictures == 0 || n < g_pictures)) {
        uint8_t *out = NULL;
        int64_t len = pion_ffmpeg_reader_next_late(h, &out, info);
        if (len < 0) {
            printf("next: %d\n", (int)len);
            exit(1);
        }
        if (info[0] == 0) {
            if (g_pictures != 0 || pion_ffmpeg_reader_seek(h, 0) != 0) {
                printf("ended too early\n");
                exit(1);
            }
            continue;
        }
        // Pion's runtime takes memory above 16 MiB from the system each time and gives it back at once
        uint8_t *to = mmap(NULL, (size_t)len + 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (to == MAP_FAILED || pion_ffmpeg_reader_picture(h, out, to + 16, len) != 0) {
            printf("no picture\n");
            exit(1);
        }
        for (int64_t i = 0; i < len; i += 4096 * 7) {
            sum = sum * 31 + to[16 + i];
        }
        munmap(to, (size_t)len + 32);
        if (++n >= MOST_STAMPS) {
            exit(3);
        }
        g_at[me][n] = wall();
        g_given[me] = n;
    }
    pion_ffmpeg_reader_close(h);
    return (void *)(uintptr_t)(sum | 1);
}

// The pictures between two moments. One that was on its way at either of them counts with the part that lies within.
static double pictures(double from, double to) {
    double all = 0;
    for (int i = 0; i < FILMS; i++) {
        for (int k = 1; k <= g_given[i]; k++) {
            const double a = g_at[i][k - 1], b = g_at[i][k], x = a > from ? a : from, y = b < to ? b : to;
            all += y > x ? (y - x) / (b - a) : 0;
        }
    }
    return all;
}

static void tell_part(const char *what, int round, int part, int one, const mark_t *a, const mark_t *b, double n) {
    const double wide = b->at - a->at, cpu = b->user - a->user + b->system - a->system;
    printf("{\"what\": \"%s\", \"film\": \"%s\", \"cores\": %d, \"round\": %d, \"part\": %d, \"one\": %d, \"n\": %.3f, \"ms\": %.2f, "
           "\"cpu\": %.1f, \"system\": %.1f, \"others\": %.3f, \"steal\": %.3f, \"faults\": %lld, \"by\": [",
           what, g_film, g_cores, round, part, one, n, wide, cpu, b->system - a->system, (b->busy - a->busy - cpu) / wide,
           (b->steal - a->steal) / wide, (long long)(b->faults - a->faults));
    for (int i = 1; i <= CREW_MOST; i++) {
        printf("%s%lld", i > 1 ? ", " : "", (long long)(b->by[i] - a->by[i]));
    }
    printf("]}\n");
}

int main(int argc, char **argv) {
    pthread_t t[FILMS];
    if (argc != 6) {
        return 2;
    }
    const int is_short = strcmp(argv[3], "short") == 0;
    g_film = argv[1];
    g_cores = atoi(argv[2]);
    g_pictures = is_short ? atoi(argv[4]) : 0;
    g_one = is_short ? atoi(argv[5]) : 1;
    const double away = atof(argv[3]), counted = atof(argv[4]);
    const int rounds = atoi(argv[5]);
    const mark_t start = mark();
    for (int i = 0; i < FILMS; i++) {
        g_at[i] = malloc((MOST_STAMPS + 1) * sizeof(double));
        g_at[i][0] = start.at;
        pthread_create(&t[i], NULL, film, (void *)(intptr_t)i);
    }
    if (is_short) {
        for (int i = 0; i < FILMS; i++) {
            pthread_join(t[i], NULL);
        }
        const mark_t end = mark();
        tell_part("short", 0, 0, g_one, &start, &end, FILMS * g_pictures);
        return 0;
    }
    for (int ready = 0; ready < FILMS;) { // all are under way
        usleep(20000);
        ready = 0;
        for (int i = 0; i < FILMS; i++) {
            ready += g_given[i] >= 8;
        }
    }
    mark_t *from = calloc((size_t)rounds * 4, sizeof(mark_t)), *to = calloc((size_t)rounds * 4, sizeof(mark_t));
    int *one = calloc((size_t)rounds * 4, sizeof(int));
    for (int i = 0; i < rounds * 4; i++) {
        const int part = i % 4;
        one[i] = (part == 0 || part == 3) != (i / 4 % 2 == 1);
        g_one = one[i];
        usleep((useconds_t)(away * 1e6));
        from[i] = mark();
        usleep((useconds_t)(counted * 1e6));
        to[i] = mark();
    }
    g_stop = 1;
    for (int i = 0; i < FILMS; i++) {
        pthread_join(t[i], NULL);
    }
    for (int i = 0; i < rounds * 4; i++) {
        tell_part("long", i / 4, i % 4, one[i], &from[i], &to[i], pictures(from[i].at, to[i].at));
    }
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    printf("{\"what\": \"memory\", \"film\": \"%s\", \"cores\": %d, \"mib\": %ld}\n", g_film, g_cores, u.ru_maxrss / 1024);
    return 0;
}
