# libva-v4l2_request (AVD)

VA-API stateless V4L2 video decode driver with Apple Video Decoder (AVD) support, targeting branch `avd-fixes`. Packaged for Apple Silicon Omarchy as `libva-v4l2_request-avd` in [omacom/omarchy-pkgs](https://github.com/omacom/omarchy-pkgs) with runtime defaults in [omacom/omarchy-mac-pkgs](https://github.com/omacom/omarchy-mac-pkgs). For the wider Apple Silicon Mac repository map, see [omacom/omarchy-mac-pkgs CONTRIBUTING.md](https://github.com/omacom/omarchy-mac-pkgs/blob/main/CONTRIBUTING.md).

## Start here (disclosed references)

- [`docs/architecture.md`](docs/architecture.md) — driver pipeline, `src/` module map, and index of subsystem design docs (`API_LIFETIME.md`, `FAILURE_CLEANUP.md`, `EARLY_EXPORT_COHERENCE.md`, `DIAGNOSTICS.md`, `RPS_E.md`, `HEVC_*.md`).
- [`CONTRIBUTING.md`](CONTRIBUTING.md) — repository ownership table, build dependencies, and PR expectations.
- [`docs/SUPPORT.md`](docs/SUPPORT.md) and [`docs/support-matrix.json`](docs/support-matrix.json) — authoritative codec/profile support contract.
- [`tests/README.md`](tests/README.md) — offline fake-device, ASan/UBSan, fuzzing, and conformance test suites.

## Rules & safety invariants

- **Start from `avd-fixes`**: branch from an up-to-date `avd-fixes` in an isolated worktree or branch with one scoped concern per PR.
- **Evidence honesty**: model/fake-device tests, software fallback, safe rejection, and real AVD hardware output are distinct results. Never claim hardware decode support from offline builds or compiled-in codec files; preserve exact pass sets and full denominators.
- **Keep backend quirks in their owning layer**: VA-API negotiation, V4L2 request submission, codec parsing, and surface lifecycle belong here; kernel AVD driver work belongs in `omacom/linux-aurora` (`aurora-silicon/linux` upstream first); packaging belongs in `omacom/omarchy-pkgs`; Mac userland defaults belong in `omacom/omarchy-mac-pkgs`.
- **Hardware guard boundary**: live AVD hardware checks must use `tests/hwguard.py` with a finite deadline, idle/fault preflight, and idle final state. Stop on a new fault or decoder wedge; never unload kernel modules or repeatedly reopen a wedged decoder automatically.
- **Preserve upstream authorship & licensing**: retain original commit authors, copyright headers, and license notices when importing upstream changes.
- **No AI attribution**: omit Co-Authored-By trailers, "Generated with" banners, AI-authorship notices, and model names from commits, PR titles/descriptions, issues, code, and docs.

## Verification

Native macOS cannot compile the Linux V4L2 driver; run the C/Meson suite on Linux (or a Linux container) and always run the portable Python checks:

```bash
meson setup build-check -Db_sanitize=address,undefined
meson test -C build-check --print-errorlogs
sh tests/frame-check.sh
sh tests/shared-contexts.sh
python3 tests/ci_check.py fixtures
python3 tests/ci_check.py audit --workflow .github/workflows/checks.yml
python3 tests/support-matrix.py --self-test
python3 docs/concurrency-2026-09-18/verify.py --self-test
```

Do not claim a check ran when the Linux build environment was unavailable; report exact commands run and any skipped checks.

## Style & Git

- Match surrounding C, shell, and Python conventions; avoid unrelated formatting churn or blanket warning/sanitizer suppressions.
- Write Markdown in full unwrapped lines where introducing new prose; break at structural boundaries.
- Keep commits atomic and describe what changed.
