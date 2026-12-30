# The OCR engine (`libocr_engine.a`)

Static `ncnn` CPU (`NCNN_OPENMP=OFF`, `NCNN_SIMPLESTL=ON`, `NCNN_VULKAN=OFF`) + `PP-OCRv5 Mobile` FP16 (`det` + `rec`) behind the six-function C ABI in [`pion_ocr_engine.h`](../native/pion_ocr_engine.h).

## Building from pinned source

```sh
sh build.sh macos-arm64 /tmp/ocr-engine-out
```

Supported targets:
- `macos-arm64`
- `ios-arm64` (static archive for host app embedding, mirroring `packages/whisper`)
- `android-arm64` (requires `ANDROID_NDK`)
- `linux-x86_64`, `linux-arm64`
- `windows-x86_64`

`build.sh` verifies the `Tencent/ncnn` tarball against `source.tsv`, compiles `ncnn` with `NCNN_OPENMP=OFF` and `NCNN_SIMPLESTL=ON` (avoiding OpenMP and C++ standard library runtime conflicts across platforms), compiles `engine.cpp` with `-fno-exceptions -fno-rtti`, and merges them into a single static archive `libocr_engine.a`.

## Converting PP-OCRv5 Mobile weights to `.pocr`

Run `convert_ppocrv5.py` to fetch the official `PaddlePaddle/PP-OCRv5_mobile_det` and `PaddlePaddle/PP-OCRv5_mobile_rec` checkpoints, extract the UTF-8 dictionary from `inference.yml`, convert to FP16 ncnn via `paddle2onnx` + `pnnx`, and pack the 5 files into a single `POCR0001` `.pocr` bundle.
