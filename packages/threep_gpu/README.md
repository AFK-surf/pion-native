# threep_gpu

Thin pure-Pion bridge connecting `threep` (`AFK-surf/pion-packages` tag `threep-v0.1.1`)
with this repository's native `gpu` package (`gpu::Device`).

It pins `gpu` at the commit that `AFK-surf/invar`'s `host_gpu3d` pins. A program links one copy of `gpu`: with two
different pins the native link stops at duplicate `pion_gpu_*` symbols.

## API

- `backend_from_device(dev : gpu::Device) -> threep::GpuBackend`
- `backend_from_device_with_hooks(dev : gpu::Device, on_color_get? : () -> Unit, on_depth_get? : () -> Unit, on_tex_destroy? : () -> Unit) -> threep::GpuBackend`
- `new_renderer(width : Int, height : Int, antialias~ : Bool = false) -> Result[threep::WebGLRenderer, String]`

## Notes

- 100% pure Pion (no C sources of its own); delegates all GPU execution to `packages/gpu`.
- Maps all 13 descriptor/error enums (67 variants), 12 descriptor structs (63 fields), and
  23 `threep::GpuBackend` callbacks 1:1.
- Allocates globally unique 64-bit handle IDs from an immutable `Mutex[Int64]` (refusing
  reuse if exhausted) with zero mutable global bindings, so public functions are safe
  inside `spawn` and `Mutex::with_lock`.
- Attachment views returned by `render_target_texture` and `render_target_depth_texture`
  are reference-counted per render target and updated before invoking lifecycle hooks so
  native getter and `destroy_texture` calls pair strictly 1:1, including re-entrant hooks
  and late releases after `destroy_render_target`.
- `new_renderer` rejects non-positive sizes before opening a device and eagerly allocates
  the drawing buffer via `WebGLRenderer::clear(color=false, depth=false)` so initial
  transparent-black pixels are preserved while invalid render-target parameters fail on
  construction and close the owned device.

## License

MIT. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
