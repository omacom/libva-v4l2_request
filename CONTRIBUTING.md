# Contributing

Help make scoped, evidence-backed improvements to `libva-v4l2_request` on Apple Silicon. Read [AGENTS.md](AGENTS.md) for engineering invariants, [docs/architecture.md](docs/architecture.md) for the driver pipeline and `src/` layout, and [SECURITY.md](SECURITY.md) before reporting suspected vulnerabilities.

## Choose the owning repository

| Change or report | Repository |
| --- | --- |
| VA-API negotiation, V4L2 request handling, codec parsing, surface/request lifecycle, driver regressions | [omacom/libva-v4l2_request](https://github.com/omacom/libva-v4l2_request), branch `avd-fixes` |
| Apple AVD kernel driver and V4L2 stateless uAPI | [aurora-silicon/linux](https://github.com/aurora-silicon/linux) upstream first, carried in [omacom/linux-aurora](https://github.com/omacom/linux-aurora) |
| Arch package recipes (`libva-v4l2_request-avd`, `avd-fw`) | [omacom/omarchy-pkgs](https://github.com/omacom/omarchy-pkgs) |
| Apple Silicon defaults (`mpv`, runtime configuration) and the wider Mac repo map | [omacom/omarchy-mac-pkgs](https://github.com/omacom/omarchy-mac-pkgs/blob/main/CONTRIBUTING.md) |

Keep backend quirks in their owning layer instead of working around kernel or client bugs inside generic VA-API paths. Preserve upstream credits and licenses when importing changes.

## Branching & local setup

Branch from an up-to-date `avd-fixes` on `omacom/libva-v4l2_request` with one scoped change per PR. In a fork checkout, add the owning repository as `upstream` so you do not branch from a stale fork branch:

```sh
git remote add upstream https://github.com/omacom/libva-v4l2_request.git
git fetch upstream avd-fixes
git switch -c fix/my-topic upstream/avd-fixes
```

## Run the offline checks

Building the C driver requires Linux with a C compiler, Meson, Ninja, `pkg-config`, Linux UAPI headers, `libva`, and `libdrm` development headers. The software frame checks also require FFmpeg development libraries (`libavformat`, `libavcodec`, `libavutil`, `libswscale`); see [.github/workflows/checks.yml](.github/workflows/checks.yml) for the exact CI package set. Native macOS cannot compile the Linux V4L2 driver; use Linux (or a container) and GitHub CI.

From the repository root with a fresh build directory:

```sh
meson setup build-contrib -Db_sanitize=address,undefined
meson test -C build-contrib --print-errorlogs
sh tests/frame-check.sh
sh tests/shared-contexts.sh
python3 tests/ci_check.py fixtures
python3 tests/ci_check.py audit --workflow .github/workflows/checks.yml
python3 tests/support-matrix.py
python3 docs/concurrency-2026-09-18/verify.py --self-test
```

See [tests/README.md](tests/README.md) for the test contract. `meson test` exercises the fake-device/model unit suites, while `tests/frame-check.sh` and `tests/shared-contexts.sh` default to FFmpeg software decoding when invoked without a VA-API driver directory; hardware validation requires real Apple Silicon hardware under `tests/hwguard.py` and is never implied by an offline pass.

## Prepare a reviewable PR

- Target `avd-fixes` and use the [PR template](.github/PULL_REQUEST_TEMPLATE.md).
- Explain the trigger, before/after behavior, exact validation commands/results, and any limitations or untested paths.
- Add a focused regression test for behavior changes, and avoid unrelated formatting edits or blanket warning/sanitizer suppressions.
- Include no AI attribution in commits, PR titles/descriptions, issues, code, or docs.
- Never include private media, credentials, core dumps, or unrelated logs in a PR.

## Hardware and system boundaries

Use `tests/hwguard.py` for hardware commands, with a finite deadline, an idle/fault preflight, and an idle final state. Stop after a new fault or decoder wedge; never unload kernel modules or repeatedly reopen a wedged decoder automatically. Public PR CI must never expose a self-hosted hardware runner, host access, or secrets to untrusted code.
