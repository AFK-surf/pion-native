# `ocr`

Cross-platform offline OCR bridge for Pion over static `ncnn` CPU (`NCNN_OPENMP=OFF`, `NCNN_SIMPLESTL=ON`) + `PP-OCRv5 Mobile` FP16 (`det` + `rec`), following the engineering pattern of `packages/whisper`.

## Highlights

- **Thin C11 FFI bridge (`native/pion_ocr.{h,c}`)**: 47-bit generation-checked handle table with per-engine serialization and in-flight drain, `run_det` (reading-order sorted boxes with vertical flag) and `run_rec_argmax` (argmax + CTC deduplication inside C/C++ so raw `T × V × 4 B` logit tensors never cross FFI).
- **Safety guards**:
  - 64 MP image bomb guard (`PION_OCR_MAX_PIXELS`).
  - Compact `w × h × channels` (RGB/RGBA) buffer validation (no square `edge × edge × 4` assumption).
  - Automatic 90° counter-clockwise rotation for vertical text boxes (`h / w >= 1.5`).
  - Automatic line slicing for crops wider than `1600 px` (`PION_OCR_MAX_LINE_WIDTH`).
- **Deterministic CI double (`native/pion_ocr_fake.c`)**: zero-download fake engine linked under `[link.test]` and `scripts/c-suite.sh` to keep CI well inside the 180s budget.
- **Verified on-demand model downloads (`src/download.pion`)**: single `.pocr` bundle with `.part` resume, exact byte-length + SHA-256 verification, atomic rename, and offline-friendly errors.
- **Static cross-platform engine (`engine/`)**: builds `libocr_engine.a` for macOS arm64, iOS arm64 (host-bundled static archive), Android arm64-v8a, Linux x86_64/arm64, and Windows x86_64.

## Shipping it

On Linux (`x86_64`/`arm64`), macOS (`arm64`), Windows (`x86_64`), and Android (`arm64-v8a`), `pionc` automatically downloads, verifies, and links `libocr_engine.a` from `[prebuilt.default.*]`.

- **iOS (iOS 16+ device)**: `[prebuilt.default.*]` intentionally omits iOS (`ocr-ios-arm64.tar.xz` targets iOS 16+ physical devices, not simulators). Without explicit opt-out, `pionc` fails before linking with `E_PREBUILT_SELECT`. Your iOS host `pion.toml` must declare:

  ```toml
  [link.dep.ocr.ios]
  prebuilt = "none"
  ```

  Then fetch the static archive in your host build/packaging script and add `<dir>/lib` to your linker search paths:

  ```sh
  sh packages/ocr/engine/fetch.sh ios-arm64 <dir>
  ```
