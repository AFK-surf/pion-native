// Is this file a Whisper model, whole and sound? A part of pion_whisper.c.
//
// whisper.cpp believes what a model says of itself: sizes that do not fit end the process or reach beyond its memory,
// and it does not notice that a file ends early. So every byte is looked at here before the engine sees any, by the
// layout that convert-pt-to-ggml.py writes and whisper_model_load reads. Whatever passes has the numbers of a model
// that OpenAI (or Distil-Whisper) made, each tensor once with its one shape and type, only finite numbers, and
// nothing behind the last. test_model_damage holds what once ended the process.

typedef struct {
    const char *name;
    int64_t size;
    const char *sha256;
} pw_known_t;

static const pw_known_t PW_KNOWN[] = {
#include "pion_whisper_known.h"
};

typedef struct {
    FILE *f;
    pw_sha_t sha;
    int64_t left; // bytes behind this place
    int32_t rc;
    uint8_t *buf;
} pw_scan_t;

#define PW_BUF (1 << 20)

static void scan(pw_scan_t *s, void *to, size_t n) {
    if (s->rc != 0 || s->left < (int64_t)n) {
        s->rc = s->rc != 0 ? s->rc : PION_WHISPER_E_DAMAGED;
        memset(to, 0, n);
        return;
    }
    if (fread(to, 1, n, s->f) != n) {
        s->rc = PION_WHISPER_E_NO_FILE; // the length says that it is there
        memset(to, 0, n);
        return;
    }
    s->left -= (int64_t)n;
    pw_sha_add(&s->sha, to, n);
}

static int32_t scan_i32(pw_scan_t *s) {
    uint8_t b[4];
    scan(s, b, 4);
    return (int32_t)((uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24);
}

// How a type lies in the file: blocks of `size` bytes for `count` numbers. Of what a block begins with, `halves`
// 16-bit floats scale the rest, which can be any bits.
typedef struct {
    int32_t ftype, type, size, count, halves;
} pw_type_t;

static const pw_type_t PW_TYPES[] = {
    {0, 0, 4, 1, 0}, // f32
    {1, 1, 2, 1, 1}, // f16
    {2, 2, 18, 32, 1}, {3, 3, 20, 32, 2}, {7, 8, 34, 32, 1}, {8, 6, 22, 32, 1}, {9, 7, 24, 32, 2}, // q4_0, q4_1, q8_0, q5_0, q5_1
};

static int is_finite_half(const uint8_t *p) { return (p[1] & 0x7C) != 0x7C; }
static int is_finite_float(const uint8_t *p) { return (p[3] & 0x7F) != 0x7F || (p[2] & 0x80) == 0; }

static void scan_numbers(pw_scan_t *s, const pw_type_t *t, int64_t numbers) {
    const int64_t most = PW_BUF / t->size * t->size; // whole blocks
    int64_t left = numbers / t->count * t->size;
    while (left > 0 && s->rc == 0) {
        const size_t n = (size_t)(left < most ? left : most);
        scan(s, s->buf, n);
        int sound = 1;
        for (size_t i = 0; i < n; i += (size_t)t->size) {
            if (t->halves == 0) {
                sound &= is_finite_float(s->buf + i);
            }
            for (int k = 0; k < t->halves; k++) {
                sound &= is_finite_half(s->buf + i + 2 * k);
            }
        }
        if (!sound && s->rc == 0) {
            s->rc = PION_WHISPER_E_DAMAGED;
        }
        left -= (int64_t)n;
    }
}

typedef struct {
    int32_t vocab, state, layers_in, layers_out, mels;
    const pw_type_t *type;
} pw_shape_t;

// A tensor of a block by what follows "blocks.<n>.": numbers in each direction, in units of the state's size.
typedef struct {
    const char *name;
    int8_t dims, a, b;
} pw_part_t;

static const pw_part_t PW_PARTS[] = {
    {"attn_ln.weight", 1, 1, 0},    {"attn_ln.bias", 1, 1, 0},    {"attn.query.weight", 2, 1, 1}, {"attn.query.bias", 1, 1, 0},
    {"attn.key.weight", 2, 1, 1},   {"attn.value.weight", 2, 1, 1}, {"attn.value.bias", 1, 1, 0}, {"attn.out.weight", 2, 1, 1},
    {"attn.out.bias", 1, 1, 0},     {"mlp_ln.weight", 1, 1, 0},   {"mlp_ln.bias", 1, 1, 0},       {"mlp.0.weight", 2, 1, 4},
    {"mlp.0.bias", 1, 4, 0},        {"mlp.2.weight", 2, 4, 1},    {"mlp.2.bias", 1, 1, 0},
    // of the decoder alone
    {"cross_attn_ln.weight", 1, 1, 0}, {"cross_attn_ln.bias", 1, 1, 0}, {"cross_attn.query.weight", 2, 1, 1},
    {"cross_attn.query.bias", 1, 1, 0}, {"cross_attn.key.weight", 2, 1, 1}, {"cross_attn.value.weight", 2, 1, 1},
    {"cross_attn.value.bias", 1, 1, 0}, {"cross_attn.out.weight", 2, 1, 1}, {"cross_attn.out.bias", 1, 1, 0},
};
#define PW_PARTS_IN 15
#define PW_PARTS_OUT 24
#define PW_SINGLES 11
#define PW_MOST_TENSORS (PW_SINGLES + 32 * (PW_PARTS_IN + PW_PARTS_OUT))

// The number of the tensor called `name` and its shape; -1 when no model of this shape has one.
static int find_tensor(const pw_shape_t *m, const char *name, int32_t ne[3], const pw_type_t **type) {
    const pw_type_t *f32 = &PW_TYPES[0], *conv = m->type == f32 ? f32 : &PW_TYPES[1];
    const int32_t n = m->state;
    const struct {
        const char *name;
        int32_t ne[3];
        const pw_type_t *type;
    } singles[PW_SINGLES] = {
        {"encoder.positional_embedding", {n, 1500, 1}, f32}, {"encoder.conv1.weight", {3, m->mels, n}, conv},
        {"encoder.conv1.bias", {1, n, 1}, f32},              {"encoder.conv2.weight", {3, n, n}, conv},
        {"encoder.conv2.bias", {1, n, 1}, f32},              {"encoder.ln_post.weight", {n, 1, 1}, f32},
        {"encoder.ln_post.bias", {n, 1, 1}, f32},            {"decoder.positional_embedding", {n, 448, 1}, f32},
        {"decoder.token_embedding.weight", {n, m->vocab, 1}, m->type},
        {"decoder.ln.weight", {n, 1, 1}, f32},               {"decoder.ln.bias", {n, 1, 1}, f32},
    };
    for (int i = 0; i < PW_SINGLES; i++) {
        if (strcmp(name, singles[i].name) == 0) {
            memcpy(ne, singles[i].ne, sizeof singles[i].ne);
            *type = singles[i].type;
            return i;
        }
    }
    const int out = strncmp(name, "decoder.blocks.", 15) == 0;
    if (!out && strncmp(name, "encoder.blocks.", 15) != 0) {
        return -1;
    }
    const char *p = name + 15;
    int block = 0, digits = 0;
    for (; *p >= '0' && *p <= '9' && digits < 2; p++, digits++) {
        block = block * 10 + (*p - '0');
    }
    if (digits == 0 || (digits == 2 && block < 10) || *p != '.' || block >= (out ? m->layers_out : m->layers_in)) {
        return -1;
    }
    for (int i = 0; i < (out ? PW_PARTS_OUT : PW_PARTS_IN); i++) {
        if (strcmp(p + 1, PW_PARTS[i].name) == 0) {
            ne[0] = PW_PARTS[i].a * n;
            ne[1] = PW_PARTS[i].dims == 2 ? PW_PARTS[i].b * n : 1;
            ne[2] = 1;
            *type = PW_PARTS[i].dims == 2 ? m->type : f32;
            return PW_SINGLES + (out ? 32 * PW_PARTS_IN + block * PW_PARTS_OUT : block * PW_PARTS_IN) + i;
        }
    }
    return -1;
}

static void scan_head(pw_scan_t *s, pw_shape_t *m) {
    static const int32_t SIZES[5][3] = {{384, 6, 4}, {512, 8, 6}, {768, 12, 12}, {1024, 16, 24}, {1280, 20, 32}};
    const int32_t magic = scan_i32(s);
    int32_t h[11];
    for (int i = 0; i < 11; i++) {
        h[i] = scan_i32(s);
    }
    m->vocab = h[0];
    m->state = h[2];
    m->layers_in = h[4];
    m->layers_out = h[8];
    m->mels = h[9];
    m->type = NULL;
    int sized = 0;
    for (int i = 0; i < 5; i++) {
        sized |= h[2] == SIZES[i][0] && h[3] == SIZES[i][1] && h[4] == SIZES[i][2];
    }
    for (size_t i = 0; i < sizeof PW_TYPES / sizeof *PW_TYPES; i++) {
        if (h[10] >= 0 && h[10] / 1000 <= 2 && h[10] % 1000 == PW_TYPES[i].ftype) {
            m->type = &PW_TYPES[i];
        }
    }
    const int is_model = magic == 0x67676d6c && sized && m->type != NULL && h[0] >= 51864 && h[0] <= 51866 && h[1] == 1500 && h[5] == 448 &&
                         h[6] == h[2] && h[7] == h[3] && h[8] >= 1 && h[8] <= h[4] && (h[9] == 80 || h[9] == 128);
    if (!is_model && s->rc != PION_WHISPER_E_NO_FILE) {
        s->rc = PION_WHISPER_E_NOT_A_MODEL;
    }
}

static void scan_words(pw_scan_t *s, const pw_shape_t *m) {
    const int32_t mels = scan_i32(s), bins = scan_i32(s);
    if (s->rc == 0 && (mels != m->mels || bins != 201)) {
        s->rc = PION_WHISPER_E_DAMAGED;
    }
    if (s->rc == 0) {
        scan_numbers(s, &PW_TYPES[0], (int64_t)mels * bins);
    }
    const int32_t words = scan_i32(s);
    if (s->rc == 0 && words != 50257) {
        s->rc = PION_WHISPER_E_DAMAGED;
    }
    for (int32_t i = 0; i < words && s->rc == 0; i++) {
        const int32_t n = scan_i32(s);
        if (n < 0 || n > 1024) {
            s->rc = s->rc != 0 ? s->rc : PION_WHISPER_E_DAMAGED;
        } else {
            scan(s, s->buf, (size_t)n);
        }
    }
}

static void scan_tensors(pw_scan_t *s, const pw_shape_t *m) {
    uint8_t seen[PW_MOST_TENSORS] = {0};
    int count = 0;
    while (s->rc == 0 && s->left > 0) {
        const int32_t dims = scan_i32(s), length = scan_i32(s), kind = scan_i32(s);
        int32_t ne[3] = {1, 1, 1}, want[3] = {0, 0, 0};
        char name[64] = {0};
        const pw_type_t *type = NULL;
        if (dims < 1 || dims > 3 || length < 1 || length >= (int32_t)sizeof name) {
            s->rc = s->rc != 0 ? s->rc : PION_WHISPER_E_DAMAGED;
            return;
        }
        for (int i = 0; i < dims; i++) {
            ne[i] = scan_i32(s);
        }
        scan(s, name, (size_t)length);
        const int at = s->rc == 0 && strlen(name) == (size_t)length ? find_tensor(m, name, want, &type) : -1;
        if (at < 0 || seen[at] || memcmp(ne, want, sizeof ne) != 0 || kind != type->type) {
            s->rc = s->rc != 0 ? s->rc : PION_WHISPER_E_DAMAGED;
            return;
        }
        seen[at] = 1;
        count++;
        scan_numbers(s, type, (int64_t)ne[0] * ne[1] * ne[2]);
    }
    if (s->rc == 0 && count != PW_SINGLES + m->layers_in * PW_PARTS_IN + m->layers_out * PW_PARTS_OUT) {
        s->rc = PION_WHISPER_E_DAMAGED;
    }
}

// Reads `f` of `size` bytes from its start. `*known` is the model's row in PW_KNOWN, or NULL.
static int32_t check_model(FILE *f, int64_t size, int32_t flags, const pw_known_t **known) {
    pw_scan_t s = {.f = f, .left = size, .buf = malloc(PW_BUF)};
    pw_shape_t m;
    char hex[65];
    *known = NULL;
    if (s.buf == NULL) {
        return PION_WHISPER_E_NOMEM;
    }
    pw_sha_start(&s.sha, 0);
    scan_head(&s, &m);
    if (s.rc == 0) {
        scan_words(&s, &m);
    }
    if (s.rc == 0) {
        scan_tensors(&s, &m);
    }
    free(s.buf);
    if (s.rc != 0) {
        return s.rc;
    }
    pw_sha_hex(&s.sha, hex);
    int same_size = 0;
    for (size_t i = 0; i < sizeof PW_KNOWN / sizeof *PW_KNOWN; i++) {
        if (strcmp(hex, PW_KNOWN[i].sha256) == 0) {
            *known = &PW_KNOWN[i];
            return 0;
        }
        same_size |= size == PW_KNOWN[i].size;
    }
    if ((flags & PION_WHISPER_OTHER) != 0) {
        return 0;
    }
    return same_size ? PION_WHISPER_E_DAMAGED : PION_WHISPER_E_UNKNOWN_MODEL;
}
