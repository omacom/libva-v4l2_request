#!/usr/bin/env python3
"""Exercise real software decoding and fail-closed campaign/cleanup paths."""
import json
import importlib.util
import os
from pathlib import Path
import signal
import shutil
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent


def interrupt_wrapper_check(root):
    """A guard stop must clean up the wrapper's coordinator, even if stalled."""
    fixture = root / 'interrupt-wrapper'
    fixture.mkdir()
    shutil.copyfile(HERE / 'resource-interrupt.py', fixture / 'resource-interrupt.py')
    # No hardware or actual campaign: the coordinator only records its identity
    # and waits. The second case forces the bounded SIGKILL cleanup path.
    (fixture / 'resource-campaign.py').write_text(
        "import os, signal, time\n"
        "from pathlib import Path\n"
        "if os.environ.get('FIXTURE_IGNORE_TERM'):\n"
        "    signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
        "pid = Path(os.environ['FIXTURE_PID'])\n"
        "tmp = pid.with_suffix('.tmp')\n"
        "tmp.write_text(str(os.getpid()))\n"
        "os.replace(tmp, pid)\n"
        "time.sleep(60)\n")
    for stubborn in (False, True):
        pidfile = fixture / ('stubborn.pid' if stubborn else 'responsive.pid')
        output = fixture / ('stubborn.jsonl' if stubborn else 'responsive.jsonl')
        env = dict(os.environ, LIBVA_HW_GUARD_LEASE='offline-fixture', FIXTURE_PID=str(pidfile))
        env.pop('FIXTURE_IGNORE_TERM', None)
        if stubborn:
            env['FIXTURE_IGNORE_TERM'] = '1'
        process = subprocess.Popen([sys.executable, str(fixture / 'resource-interrupt.py'),
                                    '--directory', str(fixture), '--output', str(output)], env=env)
        try:
            deadline = time.monotonic() + 5
            # The pid file appears atomically; also require content so a
            # partly written file is never parsed.
            while (not pidfile.exists() or not pidfile.read_text().strip()) \
                    and time.monotonic() < deadline and process.poll() is None:
                time.sleep(0.02)
            assert pidfile.exists() and pidfile.read_text().strip(), 'fixture coordinator did not start'
            child = int(pidfile.read_text())
            process.send_signal(signal.SIGTERM)
            assert process.wait(timeout=8) == 128 + signal.SIGTERM
            assert not Path('/proc', str(child)).exists(), 'wrapper left its coordinator alive'
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def main():
    spec = importlib.util.spec_from_file_location('campaign', HERE / 'resource-campaign.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    baseline = {'mapped_bytes': 10000, 'allocator': {'allocated': 1000, 'mmap': 0, 'arena': 5000}}
    retained = {'mapped_bytes': 12000, 'allocator': {'allocated': 1100, 'mmap': 0, 'arena': 7000}}
    assert not module.allocator_violations(baseline, retained, 200)
    unexplained = {'mapped_bytes': 13000, 'allocator': retained['allocator']}
    assert module.allocator_violations(baseline, unexplained, 200)
    leaked = {'mapped_bytes': 12000, 'allocator': {'allocated': 1300, 'mmap': 0, 'arena': 7000}}
    assert module.allocator_violations(baseline, leaked, 200)
    unknown = {'mapped_bytes': 12000, 'allocator': {'status': 'unavailable'}}
    assert module.allocator_violations(baseline, unknown, 200)
    # Measured on the ubuntu 26.04 x86_64 runner (software mode, so the driver
    # is not loaded): glibc extended the brk heap by 175 pages between two
    # checkpoints and the arena grew by the same amount. That is not a leak,
    # yet --max-mapped-growth-kib remains a hard ceiling even when explained.
    limits = {'fds': 0, 'maps': 0, 'mapped_bytes': 0, 'vmrss_kib': 4096, 'dmabuf_references': 0,
              'dmabuf_objects': 0, 'dmabuf_bytes': 0, 'heap_allocated_bytes': 64 * 1024}

    def checkpoint(mapped, arena, allocated, mmap=0):
        return {'fd_count': 4, 'map_count': 751, 'mapped_bytes': mapped, 'vmrss_kib': 50000,
                'dmabuf': {'status': 'none'}, 'dmabuf_references': 0, 'dmabuf_objects': 0, 'dmabuf_bytes': 0,
                'allocator': {'arena': arena, 'mmap': mmap, 'allocated': allocated, 'free': 0, 'releasable': 0}}
    start = checkpoint(198000640, 2650112, 370960)
    assert module.checkpoint_violations(start, checkpoint(198717440, 3366912, 373248), limits)
    # The documented 4 MiB mapped-byte ceiling accepts allocator-matched growth
    # up to 4 MiB, rejects growth beyond 4 MiB even when matched, and rejects
    # unexplained mapping growth below the ceiling.
    nonzero_limits = dict(limits, mapped_bytes=4096 * 1024)
    assert not module.checkpoint_violations(start, checkpoint(198717440, 3366912, 373248), nonzero_limits)
    assert not module.checkpoint_violations(start, checkpoint(198000640 + 4096 * 1024, 2650112 + 4096 * 1024, 370960), nonzero_limits)
    assert module.checkpoint_violations(start, checkpoint(198000640 + 4096 * 1024 + 4096, 2650112 + 4096 * 1024 + 4096, 370960), nonzero_limits)
    assert module.checkpoint_violations(start, checkpoint(198721536, 3366912, 373248), nonzero_limits)
    assert module.checkpoint_violations(start, checkpoint(198004736, 2650112, 370960), nonzero_limits)
    assert module.checkpoint_violations(start, checkpoint(198717440, 3366912, 436497), nonzero_limits)
    assert module.checkpoint_violations(start, dict(checkpoint(198717440, 3366912, 373248), fd_count=5), nonzero_limits)
    # Shrinking arena or mmap cannot offset growth in the other counter to hide
    # unexplained mapped bytes.
    mmap_start = checkpoint(198000640, 2650112, 370960, mmap=4096)
    assert module.checkpoint_violations(mmap_start, checkpoint(198004736, 2646016, 370960, mmap=8192), nonzero_limits)
    assert module.checkpoint_violations(mmap_start, checkpoint(198004736, 2654208, 370960, mmap=0), nonzero_limits)
    # Partial or mixed allocator accounting fails closed.
    partial = dict(checkpoint(198004736, 2650112, 370960), allocator={'allocated': 370960})
    assert module.checkpoint_violations(start, partial, nonzero_limits)
    mixed = module.summarize_campaign([start, dict(checkpoint(198000640, 2650112, 370960), allocator={'status': 'unavailable'})], nonzero_limits)
    assert not mixed['passed'] and 'inconsistent allocator accounting across checkpoints' in mixed['violations']
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        interrupt_wrapper_check(root)
        base = [sys.executable, str(HERE / 'resource-campaign.py')]
        subprocess.run(base + ['prepare', '--directory', str(root)], check=True, timeout=90)
        run = base + ['run', '--directory', str(root), '--cycles', '4', '--max-mapped-growth-kib', '4096']
        good = root / 'good.jsonl'
        subprocess.run(run + ['--output', str(good)], check=True, timeout=30)
        records = [json.loads(line) for line in good.read_text().splitlines()]
        assert records[-1]['passed'] and records[-1]['cycles'] == 4
        assert records[-1]['decoded_frames'] == 24 * 2 * 24
        assert [r['cycle'] for r in records if r['type'] == 'sample'] == list(range(5))
        original = (root / 'inputs.json').read_text()
        manifest = json.loads(original)
        manifest['inputs'][0]['md5'] = '0' * 32
        (root / 'inputs.json').write_text(json.dumps(manifest))
        bad = subprocess.run(run + ['--output', str(root / 'bad-pixels.jsonl')], capture_output=True, text=True, timeout=30)
        assert bad.returncode and 'pixels differ from independent reference' in bad.stderr
        assert not json.loads((root / 'bad-pixels.jsonl').read_text().splitlines()[-1])['passed']
        (root / 'inputs.json').write_text(original)
        manifest = json.loads(original)
        manifest['inputs'][0]['sha256'] = '0' * 64
        (root / 'inputs.json').write_text(json.dumps(manifest))
        bad = subprocess.run(run + ['--output', str(root / 'bad-input.jsonl')], capture_output=True, text=True, timeout=10)
        assert bad.returncode and 'input checksum changed' in bad.stderr
        assert not (root / 'bad-input.jsonl').exists()
        (root / 'inputs.json').write_text(original)
        env = os.environ.copy()
        env.pop('LIBVA_HW_GUARD_LEASE', None)
        bad = subprocess.run(run + ['--mode', 'normal', '--output', str(root / 'unguarded.jsonl')], env=env,
                             capture_output=True, text=True, timeout=10)
        assert bad.returncode and 'requires hwguard' in bad.stderr
        assert not (root / 'unguarded.jsonl').exists()
        output = root / 'interrupt.jsonl'
        with (root / 'interrupt.log').open('w') as log:
            process = subprocess.Popen(base + ['run', '--directory', str(root), '--cycles', '1000000', '--output', str(output)], stdout=log, stderr=log)
            child = None
            try:
                deadline = time.monotonic() + 20
                while time.monotonic() < deadline:
                    if output.exists():
                        for line in output.read_text().splitlines():
                            try:
                                record = json.loads(line)
                            except json.JSONDecodeError:
                                continue
                            if record.get('type') == 'sample':
                                child = record['pid']
                                break
                    if child is not None:
                        break
                    if process.poll() is not None:
                        raise AssertionError('workload exited before interruption')
                    time.sleep(0.02)
                assert child is not None, 'no checkpoint before deadline'
                process.send_signal(signal.SIGTERM)
                assert process.wait(timeout=10) == 128 + signal.SIGTERM
                assert not Path('/proc', str(child)).exists(), 'interrupted workload survived'
                assert not json.loads(output.read_text().splitlines()[-1])['passed']
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
        print('PASS: resource pixels/checkpoints, bad reference/input, guard refusal, interrupted-child cleanup')


if __name__ == '__main__':
    main()
