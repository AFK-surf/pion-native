// The few calls the bridge needs, over whisper.cpp. No exception leaves this file.
#define PWE_BUILD 1
#include "pion_whisper_engine.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <string>

#include "ggml-backend.h"
#include "whisper.h"

extern "C" {
const char *pw_cpu_name(void);
// For pion_whisper_share.h, which ggml asks in the thread that calls it. Not `thread_local`: on Apple's systems C cannot see that.
__thread int pw_processors = 0;
}

struct pwe_model {
    whisper_context *c;
    bool gpu;
};
struct pwe_job {
    pwe_model *m;
    whisper_state *s;
};

namespace {
void quiet(enum ggml_log_level, const char *, void *) {}

struct source {
    pwe_read_fn read;
    pwe_end_fn end;
    void *ctx;
};

struct running {
    pwe_run *r;
    std::atomic<bool> broken{false};
    int given = 0;
};

bool stops(void *p) {
    auto *x = static_cast<running *>(p);
    return x->broken.load() || x->r->stop(x->r->ctx) != 0;
}

void on_segment(whisper_context *, whisper_state *s, int, void *p) {
    auto *x = static_cast<running *>(p);
    const char *lang = whisper_lang_str(whisper_full_lang_id_from_state(s));
    if (lang != nullptr) {
        std::strncpy(x->r->found, lang, sizeof x->r->found - 1);
    }
    for (const int n = whisper_full_n_segments_from_state(s); x->given < n; x->given++) {
        const char *text = whisper_full_get_segment_text_from_state(s, x->given);
        x->r->heard(x->r->ctx, whisper_full_get_segment_t0_from_state(s, x->given) * 10,
                    whisper_full_get_segment_t1_from_state(s, x->given) * 10, text != nullptr ? text : "");
    }
}

void on_progress(whisper_context *, whisper_state *, int percent, void *p) {
    auto *x = static_cast<running *>(p);
    x->r->progress(x->r->ctx, percent);
}

// Weights that are numbers can still overflow on the way, and what picks a word cannot take a NaN.
void on_logits(whisper_context *c, whisper_state *, const whisper_token_data *, int, float *logits, void *p) {
    const int n = whisper_n_vocab(c);
    for (int i = 0; i < n; i++) {
        if (std::isnan(logits[i]) || logits[i] == INFINITY) {
            static_cast<running *>(p)->broken = true;
            for (int k = 0; k < n; k++) {
                logits[k] = 0;
            }
            return;
        }
    }
}
} // namespace

int32_t pwe_abi(void) { return PWE_ABI; }
const char *pwe_cpu(void) { return pw_cpu_name(); }
int32_t pwe_language(const char *code) {
    // whisper_lang_id also takes the name in English
    return std::strlen(code) <= 3 && whisper_lang_id(code) >= 0;
}

pwe_model *pwe_model_open(pwe_read_fn read, pwe_end_fn end, void *ctx, int32_t gpu) {
    whisper_log_set(quiet, nullptr);
    try {
        source from = {read, end, ctx};
        whisper_model_loader l = {&from,
                                  [](void *p, void *to, size_t n) {
                                      auto *f = static_cast<source *>(p);
                                      f->read(f->ctx, to, n);
                                      return n;
                                  },
                                  [](void *p) {
                                      auto *f = static_cast<source *>(p);
                                      return f->end(f->ctx) != 0;
                                  },
                                  [](void *) {}};
        whisper_context_params params = whisper_context_default_params();
        params.use_gpu = gpu != 0 && ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_GPU) != nullptr;
        whisper_context *c = whisper_init_with_params_no_state(&l, params);
        return c != nullptr ? new pwe_model{c, params.use_gpu} : nullptr;
    } catch (...) {
        return nullptr;
    }
}

void pwe_model_close(pwe_model *m) {
    if (m != nullptr) {
        whisper_free(m->c);
        delete m;
    }
}
int32_t pwe_model_multilingual(const pwe_model *m) { return whisper_is_multilingual(m->c); }
int32_t pwe_model_on_gpu(const pwe_model *m) { return m->gpu; }

pwe_job *pwe_job_open(pwe_model *m) {
    try {
        whisper_state *s = whisper_init_state(m->c);
        return s != nullptr ? new pwe_job{m, s} : nullptr;
    } catch (...) {
        return nullptr;
    }
}

void pwe_job_close(pwe_job *j) {
    if (j != nullptr) {
        whisper_free_state(j->s);
        delete j;
    }
}

int32_t pwe_job_run(pwe_job *j, pwe_run *r) {
    running x;
    x.r = r;
    try {
        if (r->language[0] != '\0' && !pwe_language(r->language)) {
            return PWE_LANGUAGE;
        }
        if (!whisper_is_multilingual(j->m->c) &&
            (r->translate || (r->language[0] != '\0' && std::strcmp(r->language, "en") != 0))) {
            return PWE_LANGUAGE;
        }
        whisper_full_params p = whisper_full_default_params(WHISPER_SAMPLING_BEAM_SEARCH);
        p.n_threads = r->threads;
        pw_processors = r->processors;
        p.translate = r->translate != 0;
        p.print_progress = p.print_realtime = p.print_special = p.print_timestamps = false;
        p.language = !whisper_is_multilingual(j->m->c) ? "en" : r->language[0] != '\0' ? r->language : "auto";
        p.initial_prompt = r->prompt[0] != '\0' ? r->prompt : nullptr;
        p.suppress_nst = true;
        p.new_segment_callback = on_segment;
        p.progress_callback = on_progress;
        p.abort_callback = stops;
        p.encoder_begin_callback = [](whisper_context *, whisper_state *, void *q) { return !stops(q); };
        p.logits_filter_callback = on_logits;
        p.new_segment_callback_user_data = p.progress_callback_user_data = p.abort_callback_user_data =
            p.encoder_begin_callback_user_data = p.logits_filter_callback_user_data = &x;
        const int rc = whisper_full_with_state(j->m->c, j->s, p, r->pcm, r->samples);
        if (x.broken) {
            return PWE_BROKEN;
        }
        if (r->stop(r->ctx) != 0) {
            return PWE_STOPPED;
        }
        return rc == 0 ? PWE_OK : PWE_FAILED;
    } catch (...) {
        return x.broken ? PWE_BROKEN : PWE_FAILED;
    }
}
