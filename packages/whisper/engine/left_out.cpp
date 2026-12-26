// In place of ggml-backend-dl.cpp and whisper-aneforge.cpp: this library never loads code.
#include "ggml-backend-dl.h"
#include "../../src/aneforge/whisper-aneforge.h"
dl_handle * dl_load_library(const fs::path &) { return nullptr; }
void * dl_get_sym(dl_handle *, const char *) { return nullptr; }
const char * dl_error() { return "loading code is left out"; }
extern "C" int pw_no_atexit() { return 0; } // for atexit, see build.sh
extern "C" int pw_no_cxa_atexit() { return 0; } // for __cxa_atexit
extern "C" whisper_aneforge_context * whisper_aneforge_init(const char *) { return nullptr; }
extern "C" void whisper_aneforge_encode(whisper_aneforge_context *, int64_t, int64_t, const float *, float *) {}
extern "C" void whisper_aneforge_free(whisper_aneforge_context *) {}
