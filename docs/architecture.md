# Architecture

`libva-v4l2_request` implements a Linux VA-API backend (`v4l2_request_drv_video.so`) that translates stateless codec picture parameters and slice data from VA-API clients into Linux V4L2 Request API ioctls for the Apple Video Decoder (AVD) kernel driver.

## End-to-end pipeline

```text
VA-API client (mpv / FFmpeg / Chromium)
  └── libva loader ──► v4l2_request_drv_video.so (this repo, branch avd-fixes)
        └── V4L2 Media & Video Request API (/dev/media*, /dev/video*, DMA-BUF)
              └── Apple AVD kernel driver (omacom/linux-aurora, upstream aurora-silicon/linux) + avd-fw
                    └── Packaged as libva-v4l2_request-avd in omacom/omarchy-pkgs
                          └── Configured on Apple Silicon Macs by omacom/omarchy-mac-pkgs (omarchy-mac)
```

## Source module map (`src/`)

| File(s) | Responsibility |
| --- | --- |
| `v4l2_request.h` | Shared driver, context, surface, buffer, and request state structures plus internal helper declarations. |
| `api.c`, `driver.c`, `handles.c` | VA-API driver entrypoints (`__vaDriverInit_*`), device probing/capabilities, profile/entrypoint/attribute queries, and handle table lifetime validation. |
| `context.c`, `surface.c`, `buffer.c` | VA context creation/teardown, `vaBeginPicture` / `vaRenderPicture` / `vaEndPicture` picture entrypoints, media request allocation, V4L2 queue format & dimension admission, surface/DMA-BUF allocation & export, `vaSyncSurface`, early-export synchronization, and VA buffer lifecycle. |
| `decode.c` | V4L2 stateless request submission, capture synchronization, and error/timeout handling. |
| `codec_h264.c`, `codec_hevc.c`, `codec_vp9.c`, `codec_vp8.c`, `codec_av1.c`, `codec_mpeg2.c`, `bits.h` | Per-codec VA parameter translation into V4L2 stateless control structures and bitstream/RPS helpers. Only profiles validated in `docs/support-matrix.json` carry hardware claims. |
| `image.c`, `convert.c` | VAImage readback and tiling/pixel format conversion. |
| `diag.c`, `hevc_trace.c` | Redacted decoder diagnostics and opt-in HEVC reference-picture-set control tracing. |

## Key invariants & deep-dive docs

Consult the matching subsystem contract before modifying critical paths:

- **Public handle & state lifetimes**: [`docs/API_LIFETIME.md`](API_LIFETIME.md) — invalid handle rejection, teardown ordering, and cross-context safety.
- **Error-path & request cleanup**: [`docs/FAILURE_CLEANUP.md`](FAILURE_CLEANUP.md) — fault injection unwinds, monotonic sync deadlines, and no leaked requests/buffers.
- **Early DMA-BUF export coherence**: [`docs/EARLY_EXPORT_COHERENCE.md`](EARLY_EXPORT_COHERENCE.md) — synchronizing surfaces exported before decode completion.
- **Concurrency & resource bounds**: [`docs/CONCURRENCY_STRESS.md`](CONCURRENCY_STRESS.md), [`docs/CONCURRENT_VA_HARDWARE.md`](CONCURRENT_VA_HARDWARE.md), [`docs/HEVC_CONCURRENCY.md`](HEVC_CONCURRENCY.md), [`docs/RESOURCE_CHURN.md`](RESOURCE_CHURN.md).
- **Codec specifics**: [`docs/H264_ADVANCED_SYNTAX.md`](H264_ADVANCED_SYNTAX.md), [`docs/HEVC_RANGE_EXTENSIONS.md`](HEVC_RANGE_EXTENSIONS.md), [`docs/HEVC_REFTRACE.md`](HEVC_REFTRACE.md), [`docs/RPS_E.md`](RPS_E.md), [`docs/CODEC_FEASIBILITY.md`](CODEC_FEASIBILITY.md).
- **Diagnostics, support contract & testing**: [`docs/DIAGNOSTICS.md`](DIAGNOSTICS.md), [`docs/SUPPORT.md`](SUPPORT.md), [`docs/CORPUS.md`](CORPUS.md), [`docs/FUZZING.md`](FUZZING.md), [`tests/README.md`](../tests/README.md).

## Cross-repository ownership

- **Driver & V4L2 request translation**: here (`omacom/libva-v4l2_request`, `avd-fixes`).
- **Apple AVD kernel driver**: `aurora-silicon/linux` upstream first, carried via `omacom/linux-aurora` (`integration/aurora-7.3`).
- **Package recipe & signing**: `omacom/omarchy-pkgs` (`pkgbuilds/libva-v4l2_request-avd` and `pkgbuilds/avd-fw`).
- **Mac userland defaults (`mpv`, environment setup) & full Mac repo map**: [omacom/omarchy-mac-pkgs](https://github.com/omacom/omarchy-mac-pkgs/blob/main/CONTRIBUTING.md).
