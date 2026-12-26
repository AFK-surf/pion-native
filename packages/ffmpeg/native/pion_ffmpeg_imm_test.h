// `Reader::open_imm`, over a runtime of Pion that counts who holds the bytes, and frees them as soon as nobody does.
#include "pion_ffmpeg_imm.c"

typedef struct {
    atomic_int count, frozen; // only what is frozen may be counted by several threads
    uint8_t *data;
    int64_t len;
} block_t;

void pion_rc_freeze(void *object) { atomic_store(&((block_t *)object)->frozen, 1); }
void pion_rc_inc(void *object) { atomic_fetch_add(&((block_t *)object)->count, 1); }
void pion_rc_dec(void *object) {
    block_t *b = object;
    CHECK(atomic_load(&b->frozen));
    int left = atomic_fetch_sub(&b->count, 1) - 1;
    CHECK(left >= 0);
    if (left == 0) {
        memset(b->data, 0xdd, (size_t)b->len); // no film any more for whoever still reads there
        free(b->data);
        b->data = NULL;
    }
}

// A copy of `data` behind `before` other bytes and before some more, all held by the caller.
static void fill_block(block_t *b, const uint8_t *data, int64_t len, int64_t before) {
    memset(b, 0, sizeof(*b));
    b->len = before + len + 100;
    b->data = malloc((size_t)b->len);
    CHECK(b->data != NULL);
    memset(b->data, 0xa5, (size_t)b->len);
    memcpy(b->data + before, data, (size_t)len);
    atomic_store(&b->count, 1);
}

// As Pion calls it: the view is gone when it comes back.
static int64_t open_imm(block_t *b, int64_t from, int64_t len, const int64_t *cfg) {
    struct {
        void *owner;
        const uint8_t *data;
        int64_t len;
    } *view = malloc(sizeof(*view));
    CHECK(view != NULL);
    view->owner = b;
    view->data = b->data + from;
    view->len = len;
    int64_t r = pion_ffmpeg_reader_open_imm(&view, cfg);
    view->owner = NULL;
    free(view);
    return r;
}

// From the whole or a piece of it, also when only the reader still holds it: all is as from a copy, and it lets go once.
static void test_imm(void) {
    static const char *const files[] = {"a.mkv", "b.mp4", "c.ts"};
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    char path[512];
    for (int i = 0; i < 6; i++) {
        int64_t len = 0, before = i < 3 ? 0 : 4097;
        uint8_t *data = slurp(at(path, files[i % 3]), &len);
        block_t b;
        fill_block(&b, data, len, before);
        int64_t copy = pion_ffmpeg_reader_open_bytes(data, len, cfg), r = open_imm(&b, before, len, cfg);
        CHECK(copy > 0 && r > 0);
        EQ(atomic_load(&b.count), 2);
        if (before != 0) {
            pion_rc_dec(&b);
        }
        expect_same(copy, r, 1000);
        static const int64_t to[] = {1300000, 0};
        for (int k = 0; k < 2; k++) {
            EQ(pion_ffmpeg_reader_seek(copy, to[k]), 0);
            EQ(pion_ffmpeg_reader_seek(r, to[k]), 0);
            expect_same(copy, r, 5);
        }
        EQ(pion_ffmpeg_reader_close(copy), 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        if (before == 0) { // the caller's again, as it was
            EQ(atomic_load(&b.count), 1);
            CHECK(memcmp(b.data, data, (size_t)len) == 0);
            pion_rc_dec(&b);
        }
        EQ(atomic_load(&b.count), 0);
        EQ(pion_ffmpeg_reader_close(r), PION_FFMPEG_E_BAD_HANDLE);
        free(data);
    }
}

// Whatever keeps it from being opened, the bytes are the caller's alone again.
static void test_imm_refused(void) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    int64_t bad[PION_FFMPEG_RCFG_CELLS] = {1, 1, -1, 0, 0, 0, 1};
    static const char text[] = "not a video at all";
    char path[512];
    int64_t len = 0;
    uint8_t *data = slurp(at(path, "b.mp4"), &len);
    block_t b;
    fill_block(&b, data, len, 0);
    EQ(open_imm(&b, 0, len, bad), PION_FFMPEG_E_BAD_ARG);
    EQ(atomic_load(&b.count), 1);
    EQ(open_imm(&b, 0, 0, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(atomic_load(&b.count), 1);
    CHECK(open_imm(&b, 0, len / 2, cfg) < 0); // the index is behind that
    EQ(atomic_load(&b.count), 1);
    pion_rc_dec(&b);
    fill_block(&b, (const uint8_t *)text, sizeof(text) - 1, 0);
    CHECK(open_imm(&b, 0, sizeof(text) - 1, cfg) < 0);
    EQ(atomic_load(&b.count), 1);
    pion_rc_dec(&b);
    free(data);
}

// Bytes that outlive the reader: nobody is told, neither of its end nor of a refusal.
static void test_imm_untold(void) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    int64_t bad[PION_FFMPEG_RCFG_CELLS] = {1, 1, -1, 0, 0, 0, 1};
    char path[512];
    int64_t len = 0;
    uint8_t *data = slurp(at(path, "b.mp4"), &len);
    int64_t copy = pion_ffmpeg_reader_open_bytes(data, len, cfg), r = pion_ffmpeg_reader_open_kept(data, len, cfg, NULL, NULL);
    CHECK(copy > 0 && r > 0);
    expect_same(copy, r, 1000);
    EQ(pion_ffmpeg_reader_close(copy), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_reader_open_kept(data, len, bad, NULL, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open_kept(data, 0, cfg, NULL, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open_kept(NULL, len, cfg, NULL, NULL), PION_FFMPEG_E_BAD_ARG);
    CHECK(pion_ffmpeg_reader_open_kept(data, len / 2, cfg, NULL, NULL) < 0);
    free(data);
}

// Closed by another thread in the middle of a read, which ends before the bytes go.
static void test_imm_close(void) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    char path[512];
    int64_t len = 0;
    uint8_t *data = slurp(at(path, "b.mp4"), &len);
    for (int i = 0; i < 5; i++) {
        if (!has_try(i)) {
            continue;
        }
        block_t b;
        fill_block(&b, data, len, 0);
        int64_t r = open_imm(&b, 0, len, cfg), info[15], n = 0;
        CHECK(r > 0);
        pion_rc_dec(&b);
        pthread_t t;
        CHECK(pthread_create(&t, NULL, close_reader, &r) == 0);
        while (n >= 0) {
            uint8_t *out = NULL;
            n = pion_ffmpeg_reader_next(r, &out, info);
            pion_ffmpeg_free(out);
            n = n == 0 ? pion_ffmpeg_reader_seek(r, 0) : n;
        }
        EQ(n, PION_FFMPEG_E_BAD_HANDLE);
        pthread_join(t, NULL);
        EQ(atomic_load(&b.count), 0);
    }
    free(data);
}
