"""No device, fleet access, or private footage is needed for these regressions."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

from tools.factory import gpu_evidence as gate
from tools.factory import gpu_fixture
from tools.factory.gpu_export_check import check_tags, read_tags, saved_curve_check, verify_export


SHA = '5' * 40
HEX = '1' * 64
ROOT = Path(__file__).resolve().parents[2]


def _called_from(*names):
    """True when any caller up the stack is one of the named functions."""
    frame = sys._getframe(1)
    while frame is not None:
        if frame.f_code.co_name in names:
            return True
        frame = frame.f_back
    return False


def trial_log():
    n = 16
    pins = {'host': 'bachelor', 'source': SHA, 'frames': n, 'width': 1808, 'height': 2268,
            'scale': [3, 1], 'MLVApp.exe': HEX, 'igpu_recon_cuda.dll': HEX,
            'saved.marxml': HEX, 'parts': [HEX]}
    lines = ['HOST BACHELOR logical=20', 'DEVICE NVIDIA test driver=123',
             'PART 0 ' + HEX] + ['FILE ' + k + ' ' + HEX for k in
                                  ('MLVApp.exe', 'igpu_recon_cuda.dll', 'saved.marxml')]
    hashes = [hashlib.sha256(str(i).encode()).hexdigest() for i in range(n)]
    for t, arm in enumerate(('gpu', 'cpu', 'cpu', 'gpu', 'gpu', 'cpu'), 1):
        g = arm == 'gpu'
        flags = '111' if g else '000'
        lines.extend([f'BEGIN {t} {arm} utc', '[BATCH] LOOK_ASSIST applied frame=0',
                      '[BATCH] LOOK_ASSIST dynamic_curve source=saved keyframes=3 dynamic=true',
                      '[BATCH] FINGERPRINT dualIso=1 disoAveraging=0 disoAliasMap=1',
                      '[BATCH] DONE owner-clip exported=16 skipped=0 elapsed=2.1',
                      '[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=3.0',
                      f'TRIAL {t} {(t+1)//2} saved {arm} 3100 0 128 raw diso=1 codec=7 props=none la=1 dyn=123456789abcdef0',
                      f'ROUTE {t} ' + ','.join(f'{j}:{flags}' for j in range(n)),
                      f'PROFILE {t} {SHA[:9]} lossless 16 ' + ('16 16 16 0' if g else '0 0 0 16') +
                      ' 1,2,3,4,5,6'])
        if g:
            lines.append('[BATCH] GPU_EXPORT owner-clip gpuFrames=16 frames=16')
        for i in (0, 8):
            lines.append(f'HASH {t} {i} ' + ','.join(hashes[i:i+8]))
        for i, ev in [(0, 0.1), (8, 0.4), (15, 0.2)]:
            wb = {0: '0.470737098979065,1,0.582903102268601',
                  8: '0.44949133313286,1,0.617464997452957',
                  15: '0.463118407798914,1,0.594798369300791'}
            for tag, v in [(256, 1808), (257, 2268), (50728, wb[i]),
                           (50718, '3,1'), (50730, ev)]:
                lines.append(f'TAG {t} {i} {tag} {v}')
    return '\n'.join(lines + ['VIEWS_CLOSED']), pins


class GpuEvidenceTests(unittest.TestCase):
    def test_actual_route_coverage(self):
        log, pins = trial_log()
        self.assertEqual(len(verify_export(log, pins)['runs']), 6)
        for before, after in [('0:111', '0:000'), ('0:000', '0:111'), ('keyframes=3', 'keyframes=0'),
                              ('TRIAL 6', 'TRIAL 8'), ('HASH 2 8 ', 'HASH 2 16 '),
                              ('TAG 3 8 50730 0.4', 'TAG 3 8 50730 0.1'), ('DEVICE NVIDIA', 'DEVICE CPU'),
                              ('disoAveraging=0', 'disoAveraging=1'), ('VIEWS_CLOSED', ''),
                              ('1,2,3,4,5,6', '1,nan,3,4,5,6'), ('TRIAL 2', 'GPU_FALLBACK\nTRIAL 2'),
                              (hashlib.sha256(b'5').hexdigest(), HEX)]:
            with self.subTest(before=before):
                self.assertIn(before, log)
                with self.assertRaises(ValueError):
                    verify_export(log.replace(before, after, 1), pins)
        for name, value in [('width', 1), ('scale', [1, 1]), ('igpu_recon_cuda.dll', '0'*64),
                            ('source', '3'*40), ('saved.marxml', '4'*64), ('parts', ['5'*64])]:
            with self.subTest(name=name), self.assertRaises(ValueError):
                verify_export(log, dict(pins, **{name: value}))

    def test_both_routes_with_swapped_red_and_blue_fail(self):
        log, pins = trial_log()
        wrong = log.replace("0.44949133313286,1,0.617464997452957", "0.617464997452957,1,0.44949133313286")
        self.assertEqual(wrong.count("0.617464997452957,1,0.44949133313286"), 6)
        with self.assertRaisesRegex(ValueError, 'white balance'):
            verify_export(wrong, pins)

    def test_identical_invalid_tags_fail(self):
        log, pins = trial_log()
        with self.assertRaises(ValueError):
            verify_export(log.replace('50718 3,1', '50718 99,99'), pins)
        for i in range(16):
            log = log.replace(hashlib.sha256(str(i).encode()).hexdigest(), HEX)
        with self.assertRaises(ValueError):
            verify_export(log, pins)

    def test_tag_interpolation_and_changed_resume(self):
        saved_curve_check('abc', 'axy', 'axy')
        for resumed in ('abc', 'abx', 'axyz'):
            with self.assertRaises(ValueError):
                saved_curve_check('abc', resumed, 'axy')
        # Pinned DNG denominators, independent of the verifier at test time.
        saved = [
            (2124328, 1715551), (2131206, 1708496), (2138249, 1701728), (2142834, 1697025),
            (2149712, 1689969), (2156983, 1683593), (2163860, 1676538), (2170738, 1669483),
            (2178194, 1663426), (2185071, 1656371), (2191948, 1649316), (2199446, 1643660),
            (2205075, 1637732), (2212580, 1629827), (2219108, 1625453), (2224737, 1619525),
        ]
        edited = [
            (2124328, 1715551), (2135957, 1704080), (2149712, 1689969), (2163860, 1676538),
            (2175901, 1665778), (2189656, 1651668), (2203198, 1639708), (2215355, 1629405),
            (2228489, 1615573), (2240792, 1605523), (2255112, 1593738), (2266369, 1581882),
            (2280823, 1570329), (2295406, 1559001), (2308128, 1547110), (2320253, 1540423),
        ]
        for mode, pairs in [('saved', saved), ('fresh', edited), ('resume', edited)]:
            step = 2 if mode == 'saved' else 4
            tags = [{50730: [(10+step*i)/100], 50728: [1e6/r, 1, 1e6/b], 50718: [3, 1]}
                    for i, (r, b) in enumerate(pairs)]
            check_tags(tags, mode)
            with self.assertRaisesRegex(ValueError, 'white balance'):
                check_tags([dict(t) | {50728: t[50728][::-1]} for t in tags], mode)
            tags[7][50728][0] += .000001
            with self.assertRaisesRegex(ValueError, 'white balance'):
                check_tags(tags, mode)
        tags = [{50730: [(10+2*i)/100], 50728: [1e6/r, 1, 1e6/b], 50718: [3, 1]}
                for i, (r, b) in enumerate(saved)]
        check_tags(tags, 'saved')
        tags[7][50730] = [.1]
        with self.assertRaises(ValueError):
            check_tags(tags, 'saved')

    def test_mesh_checks_the_trigger_and_negative_controls(self):
        log = '\n'.join([f'repeat 1920 x 512 hint={k} differs=0/20 peak=0 firstVsLast neq=0 hash={k%2:016x}'
                         for k in range(3)] + ['[dll_test] factory mesh 20 byte-identical repeats PASS',
                                               '[dll_test] RESULT: PASS'])
        gate.check_mesh(log)
        for bad in ('[dll_test] RESULT: PASS', log.replace('hint=1', 'hint=2'),
                    log.replace('0/20', '1/20'), log.replace('0001', '0000'),
                    log.replace('1920 x 512', '512 x 512')):
            with self.assertRaises(ValueError):
                gate.check_mesh(bad)

    def test_short_dng_requires_writer_tag_types_even_for_positive_ratios(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'frame.dng'
            layout = [(50718, 5, 2), (50728, 5, 3), (50730, 10, 1)]
            total_entries = len(layout) + 2
            data = bytearray(struct.pack('<4sIH', b'II*\x00', 8, total_entries))
            offset = len(data) + 12 * total_entries + 4
            for tag, kind, count in layout:
                data.extend(struct.pack('<HHII', tag, kind, count, offset))
                offset += 8 * count
            data.extend(struct.pack('<HHII', 273, 4, 1, offset))
            data.extend(struct.pack('<HHII', 279, 4, 1, 4))
            data.extend(bytes(4) + struct.pack('<II', 1, 2) * 6 + b'\x00\x00\x00\x00')
            path.write_bytes(data)
            self.assertEqual(read_tags(path), {tag: (.5,) * count for tag, _, count in layout})
            for i, (tag, kind, _) in enumerate(layout):
                changed = data.copy()
                struct.pack_into('<H', changed, 12 + 12 * i, 10 if kind == 5 else 5)
                path.write_bytes(changed)
                with self.subTest(tag=tag), self.assertRaises(ValueError):
                    read_tags(path)
            struct.pack_into('<I', data, len(data) - 8, 0)
            path.write_bytes(data)
            with self.assertRaises(ValueError):
                read_tags(path)

    def test_compile_stamp_and_codec(self):
        frames = [dict(frame_index=i, success=True, gpu_export_rc=0, raw_output_state='compressed_raw',
                       gpu_export_attempted=True, gpu_export_replaced=True, gpu_export_trusted=True)
                  for i in range(16)]
        stages = {k: {'avg_ms': 1} for k in ('frame_total_ms', 'llrawproc_dual_iso_ms',
                                             'raw_read_decode_unpack_ms')}
        p = dict(build_id=SHA, frame_count=16, machineFingerprint={'build_sha': SHA}, frames=frames,
                 gpu_export_attempted_frames=16, gpu_export_replaced_frames=16,
                 gpu_export_trusted_frames=16, gpu_export_skipped_frames=0, stages=stages)
        gate.profile_ok(p, True, SHA, True)
        for key in stages:
            for invalid in (True, False, '1', None, 0, -1, float('inf'), float('nan'), 10**309):
                with self.subTest(stage=key, value=invalid), self.assertRaises(ValueError):
                    gate.profile_ok(dict(p, stages=stages | {key: {'avg_ms': invalid}}), True, SHA, True)
        with self.assertRaises(ValueError):
            gate.profile_ok(p, True, SHA, False)
        with self.assertRaises(ValueError):
            gate.profile_ok(dict(p, machineFingerprint={'build_sha': '0'*40}), True, SHA, True)

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell module sampler")
    def test_module_observer_uses_loaded_files_and_refuses_overwrite(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ('MLVApp.exe', 'igpu_recon_cuda.dll', 'igpu_amaze_debayer_cuda.dll'):
                (root / name).write_bytes(name.encode())
            gate.publish(root / "binding.json", {})
            script = ROOT / "tools/factory/Write-GpuPreviewModules.ps1"
            command = """
$ErrorActionPreference = 'Stop'
@{host=[Environment]::MachineName.ToLowerInvariant(); cases=@('preview'); attempt=2} |
    ConvertTo-Json | Set-Content (Join-Path $env:CASE_ROOT 'request.json')
function Get-Process {
    [CmdletBinding()]param([int]$Id)
    $loaded = @(Get-ChildItem -LiteralPath $env:CASE_ROOT -Filter '*.dll' |
        ForEach-Object { [pscustomobject]@{ ModuleName=$_.Name; FileName=$_.FullName } })
    $app = [pscustomobject]@{Id=$Id; HasExited=$false; Modules=$loaded
        MainModule=@{FileName=(Join-Path $env:CASE_ROOT 'MLVApp.exe')}}
    $app | Add-Member ScriptMethod Dispose {}
    $app
}
& $env:SAMPLER -RequestDir $env:CASE_ROOT -AppProcessId 12 -Scale 4 -Mode warm
"""
            def sample():
                return subprocess.run(['pwsh', '-NoProfile', '-Command', command],
                                      env=dict(os.environ, CASE_ROOT=tmp, SAMPLER=str(script)),
                                      capture_output=True, timeout=20)
            proc = sample()
            self.assertEqual(proc.returncode, 0, proc.stderr)
            path = root / 'preview-4-warm.modules.json'
            observed = json.loads(path.read_text())
            self.assertEqual(observed['debayer'], gate.digest(root / 'igpu_amaze_debayer_cuda.dll'))
            self.assertEqual(observed['dll'], gate.digest(root / 'igpu_recon_cuda.dll'))
            self.assertEqual(observed['pid'], 12)
            self.assertNotEqual(sample().returncode, 0)
            self.assertEqual(json.loads(path.read_text()), observed)

    def test_preview_requires_live_module_hashes_for_the_measured_process(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            binding = dict(exe=HEX, dll='a'*64, debayer='b'*64)
            gate.publish(root / 'binding.json', binding)
            plan = dict(source=SHA, host='bachelor', attempt=1)
            row = dict(scale=2, mode='warm', frames=3, cuda_frames=3)
            process = dict(id=123, exitCode=0, timedOut=False, startedAtUtc='2026-11-19T07:00:00Z',
                           endedAtUtc='2026-11-19T07:00:10Z')
            executable = dict(sha256=HEX, embeddedCommit=SHA, dirty=0)
            gui = dict(process=process, inputBindings=dict(executable=executable),
                       validation=dict(ok=True, presentedFrames=3))
            gate.publish(root / 'preview-2-warm.receipt.json', gui)
            path = root / 'preview-2-warm.modules.json'
            observed = dict(binding, host='bachelor', pid=123, attempt=1, scale=2, mode='warm',
                            binding=gate.digest(root / 'binding.json'), observedUtc='2026-11-19T07:00:01Z')
            gate.publish(path, observed)
            gate.check_modules(root, binding, plan, row)
            for change in (dict(debayer='e'*64), dict(dll=None), dict(exe='c'*64), dict(attempt=2),
                           dict(host='ultra-magnus'), dict(pid=456), dict(scale=4), dict(mode='cold'),
                           dict(observedUtc='2026-11-19T07:01:00Z'), dict(binding='0'*64)):
                gate.publish(path, dict(observed, **change))
                with self.subTest(change=change), self.assertRaises(ValueError):
                    gate.check_modules(root, binding, plan, row)
            gate.publish(path, dict(observed, dll=None, debayer=None))
            gate.check_modules(root, binding, plan, dict(row, cuda_frames=0))

    def test_preview_requires_independent_geometry_and_actual_scale(self):
        reference, rows = {}, []
        for scale in (1, 2, 4, 8):
            reference[str(scale)] = {}
            for mode in ('cold', 'warm', 'seek', 'pause', 'aba', 'no-readback'):
                actual = 1 if scale == 8 or mode in ('pause', 'seek') else scale
                reason = 'DECLARED_CLAMP' if scale != actual else ''
                pin = dict(backend='cuda', actual_scale=actual, reason=reason, trace=['a', 'b', 'a'],
                           display_hash=HEX, rawc_height=756, rawc_width=1808)
                reference[str(scale)][mode] = pin
                rows.append(dict(scale=scale, actual_scale=actual, reason=reason, frames=3, cuda_frames=3,
                                 mode=mode, trace=list(pin['trace']), display_hash=HEX,
                                 display_height=756, display_width=1808, readbacks=0))
        gate.check_preview(rows, reference)
        for scale, mode, actual, reason in ((8, 'no-readback', 8, ''), (4, 'no-readback', 1, 'DECLARED_CLAMP'),
                                            (2, 'warm', 1, 'DECLARED_CLAMP'), (8, 'pause', 1, '')):
            pin = reference[str(scale)][mode]
            changed = dict(actual_scale=actual, reason=reason)
            reference[str(scale)][mode] = dict(pin, **changed)
            with self.assertRaises(ValueError):
                gate.check_preview([dict(r, **changed) if (r['scale'], r['mode']) == (scale, mode)
                                    else r for r in rows], reference)
            reference[str(scale)][mode] = pin
        with self.assertRaises(ValueError):
            gate.check_preview([dict(r, reason='unrelated') for r in rows], reference)
        for bad in [rows[:-1], [dict(r, actual_scale=1) for r in rows],
                    [dict(r, display_width=1) for r in rows], [dict(r, readbacks=3) for r in rows],
                    [dict(r, trace=['a', 'a', 'a']) for r in rows]]:
            with self.assertRaises(ValueError):
                gate.check_preview(bad, reference)

    def test_missing_job_and_skipped_oracles(self):
        with tempfile.TemporaryDirectory() as td:
            here = Path(td)
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'bachelor')
            marker = here / 'GPU-BENCH-test.sent'
            marker.touch()
            os.utime(marker, (1, 1))
            self.assertEqual(gate.decision(plan, here)[0], 'reconcile')
        log = '\n'.join('[PASS] DualIsoPipeline.' + s for s in gate.ORACLES)
        log += '\n[SUMMARY] tests=2 assertions=9 skipped=0 failed=0'
        gate.check_oracles(log)
        with self.assertRaises(ValueError):
            gate.check_oracles(log.replace('skipped=0', 'skipped=1'))

    def test_shared_sensor_decoders_need_all_cases(self):
        for path in ('src/librtprocess/src/demosaic/amaze.cc', 'src/ca_correct/CA_correct_RT.c',
                     'src/mlv/llrawproc/dualiso_avx2.inc', 'src/processing/raw_processing_8bit_kernel.inc',
                     'src/mlv/liblj92/lj92.c', 'src/mlv/mcraw/decoder.cpp',
                     'src/mlv/OpenJPH/codestream.cpp', 'src/mlv/camid/camera_id.h'):
            self.assertEqual(gate.affected([path]), ['export', 'mesh', 'preview'], path)
        self.assertEqual(gate.affected(['src/mlv/liblj92/README.md']), [])

    @unittest.skipUnless(shutil.which('pwsh') and shutil.which('py'), 'Windows hub')
    def test_preview_refuses_live_state_before_lock_or_defaulting(self):
        with tempfile.TemporaryDirectory() as temp:
            live = Path(temp) / '.claude-state/gpu-evidence'
            live.mkdir(parents=True)
            (live / 'paused').touch()
            command = ['pwsh', '-NoProfile', '-File', str(ROOT / 'tools/factory/Invoke-GpuEvidence.ps1'),
                       '-Repo', temp, '-Preview', '-StateDir']
            for directory in ('', '  ', str(live), str(live / '..' / live.name), str(live / 'nested')):
                with self.subTest(directory=directory):
                    p = subprocess.run(command + [directory], cwd=temp, capture_output=True, timeout=20)
                    self.assertNotEqual(p.returncode, 0)
                    self.assertIn(b'private StateDir', p.stderr)
            self.assertEqual(list(live.iterdir()), [live / 'paused'])
            private = Path(temp) / 'sandbox'
            private.mkdir()
            (private / 'paused').touch()
            self.assertIn(b'paused', subprocess.run(command + [str(private)], cwd=temp,
                          capture_output=True, timeout=20, check=True).stdout)

    def test_change_selection_including_deletions(self):
        self.assertEqual(gate.affected(['docs/how-to.md']), [])
        for path in ('src/batch/BatchRunner.cpp', 'tools/factory/gpu-look.marxml'):
            self.assertIn('export', gate.affected([path]))
        for path in ('src/mlv/llrawproc/dualiso.c', 'tools/gpu/backend/igpu_recon_cuda.cu',
                     'platform/qt/GpuDisplayWindow.cpp', 'src/mlv/cache.c'):
            self.assertIn('preview', gate.affected([path]))

    def test_retry_only_terminal_jobs_and_escalate(self):
        with tempfile.TemporaryDirectory() as tmp:
            state = Path(tmp)
            plan = gate.plan_for(SHA, ['src/mlv/llrawproc/dualiso.c'], 'bachelor')
            base = state / SHA / 'bachelor'
            for i in range(1, 4):
                plan['attempt'] = i
                route = base / str(i)
                gate.publish(route / 'request.json', plan)
                self.assertEqual(gate.decision(plan, route)[0], 'pending')
                gate.publish(route / 'result.json', dict(plan, status='timeout', running=True))
                self.assertEqual(gate.work(state)[0]['role'], 'RECONCILE')
                gate.publish(route / 'venue-stage-manifest.json', dict(sourceCommit=SHA))
                gate.publish(route / 'result.json', dict(plan, status='NO_MEASUREMENT', running=False,
                                                         buildManifestSha256=gate.digest(route / 'venue-stage-manifest.json')))
                item, = gate.work(state)
                self.assertEqual(item['role'], 'BENCH' if i < 3 else 'REVIEW')
            gate.publish(route / 'result.json', dict(plan, status='measured', running=False))
            item, = gate.work(state)
            self.assertEqual(item['role'], 'REPAIR')
            (route / (item['card'] + '.sent')).touch()
            self.assertEqual(gate.work(state), [])

    def test_binding_from_clean_build_and_cuda_receipts(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'bachelor')
            gate.publish(root / 'request.json', plan)
            exe = root / 'MLVApp.exe'
            exe.write_bytes(b'MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0')
            dll = root / 'igpu_recon_cuda.dll'
            dll.write_bytes(b'recon')
            debayer = root / 'igpu_amaze_debayer_cuda.dll'
            debayer.write_bytes(b'debayer')
            harness, oracle = root / 'dll_test.exe', root / 'pipeline_tests.exe'
            harness.write_bytes(b'harness|MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0')
            oracle.write_bytes(b'oracle|MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0')
            build = dict(head=SHA, describe=SHA, dirty=False, provenanceStampShaMatchesHead=True,
                         provenanceStampSha=SHA, provenanceStampDirty=0, selfContained=True,
                         sha256=gate.digest(exe).upper(), oracleSha256=gate.digest(oracle).upper())
            pair = dict(schema='mlvapp.playback-attr-3-cuda-dll-pair-manifest.v1', sourceCommit=SHA,
                        sourceArchiveSha256=HEX,
                        files={dll.name: gate.digest(dll), debayer.name: gate.digest(debayer),
                               harness.name: gate.digest(harness)},
                        reconBackendScript=dict(exitCode=0, parityHarnessRequired=True, parityHarnessPassed=True))
            gate.publish(root / 'build-manifest.json', build)
            for change in (dict(sourceCommit='0'*40), dict(sourceArchiveSha256='0'*64),
                           dict(reconBackendScript=dict(pair['reconBackendScript'], parityHarnessRequired=False))):
                gate.publish(root / 'recon-manifest.json', dict(pair, **change))
                with self.assertRaises(ValueError):
                    gate.bind(root, exe, dll, HEX, harness, oracle)
            gate.publish(root / 'recon-manifest.json', pair)
            for change in (dict(dirty=True), dict(provenanceStampDirty=False), dict(provenanceStampSha='0'*40),
                           dict(describe='0'*40), dict(describe=SHA + '-dirty'), dict(describe=None), dict(sha256='0'*64)):
                gate.publish(root / 'build-manifest.json', dict(build, **change))
                with self.assertRaises(ValueError):
                    gate.bind(root, exe, dll, HEX, harness, oracle)
            gate.publish(root / 'build-manifest.json', build)
            fake_harness = root / 'fake_dll_test.exe'
            fake_harness.write_bytes(b'fake-harness|MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0')
            with self.assertRaisesRegex(ValueError, 'staged harness mismatch'):
                gate.bind(root, exe, dll, HEX, fake_harness, oracle)
            fake_oracle = root / 'fake_pipeline_tests.exe'
            fake_oracle.write_bytes(b'fake-oracle|MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0')
            with self.assertRaisesRegex(ValueError, 'staged oracle mismatch'):
                gate.bind(root, exe, dll, HEX, harness, fake_oracle)
            self.assertFalse((root / 'binding.json').exists())
            gate.bind(root, exe, dll, HEX, harness, oracle)
            binding = json.loads((root / 'binding.json').read_text())
            self.assertEqual(binding['exe'], gate.digest(exe))
            self.assertEqual(binding['dll'], gate.digest(dll))
            self.assertNotIn('reference', binding)
            self.assertEqual(binding['debayer'], gate.digest(debayer))
            debayer.write_bytes(b'stale')
            with self.assertRaisesRegex(ValueError, 'debayer'):
                gate.bind(root, exe, dll, HEX, harness, oracle)
            debayer.write_bytes(b'debayer')
            dll.write_bytes(b'swapped')
            with self.assertRaises(ValueError):
                gate.bind(root, exe, dll, HEX, harness, oracle)
            run = dict(plan, status='measured', running=False, exe=binding['exe'], dll=binding['dll'],
                       buildManifestSha256=gate.digest(root / 'build-manifest.json'))
            gate.publish(root / 'result.json', run)
            self.assertIn('mesh.log', gate.decision(plan, root)[1])
            mesh_plan = dict(plan, cases=['mesh'])
            mesh = '\n'.join([f'repeat 1920 x 512 hint={k} differs=0/20 peak=0 firstVsLast neq=0 hash={k%2:016x}'
                              for k in range(3)] + ['[dll_test] factory mesh 20 byte-identical repeats PASS',
                                                    '[dll_test] RESULT: PASS'])
            oracle_text = '\n'.join('[PASS] DualIsoPipeline.' + s for s in gate.ORACLES)
            oracle_text += '\n[SUMMARY] tests=2 assertions=9 skipped=0 failed=0'
            gate.publish(root / 'result.json', dict(run, cases=['mesh']))
            (root / 'mesh.log').write_text(mesh)
            (root / 'oracles.log').write_text(oracle_text)
            self.assertEqual(gate.decision(mesh_plan, root)[0], 'repair')
            (root / 'mesh.log').unlink()
            (root / 'oracles.log').unlink()
            (root / 'result.json').unlink()
            dll.write_bytes(b'recon')
            from unittest.mock import patch
            with patch.object(gate.platform, 'node', return_value='Ultra-Magnus'), patch.object(
                    gate.subprocess, 'run') as child:
                with self.assertRaisesRegex(ValueError, 'host'):
                    gate.capture_mesh(root, dll, harness, oracle, root)
                child.assert_not_called()
            def execute(command, **kw):
                text = mesh if '--factory-mesh' in command else oracle_text
                self.assertEqual(kw['stdout'], subprocess.PIPE)
                return subprocess.CompletedProcess(command, 0, stdout=text.replace('\n', '\r\n').encode())
            with patch.object(gate.platform, 'node', return_value='BACHELOR'), patch.object(
                    gate.subprocess, 'run', side_effect=subprocess.TimeoutExpired(
                        ['dll_test.exe'], 600, output=b'partial mesh stdout\n')) as child:
                with self.assertRaises(subprocess.TimeoutExpired):
                    gate.capture_mesh(root, dll, harness, oracle, root)
                child.assert_called_once()
                self.assertEqual((root / 'mesh.log').read_text(), 'partial mesh stdout\n')
            (root / 'mesh.log').unlink()
            (root / 'mesh.stderr.txt').unlink()
            with patch.object(gate.platform, 'node', return_value='BACHELOR'), patch.object(
                    gate.subprocess, 'run', side_effect=execute) as child:
                gate.capture_mesh(root, dll, harness, oracle, root)
                self.assertEqual(child.call_count, 2)
                with self.assertRaises(ValueError):
                    gate.capture_mesh(root, dll, harness, oracle, root)
                self.assertEqual(child.call_count, 2)
            gate.publish(root / 'result.json', dict(run, cases=['mesh']))
            self.assertEqual(gate.decision(mesh_plan, root)[0], 'verified')
            record = json.loads((root / 'mesh-run.json').read_text())
            for change in (dict(host='ultra-magnus'), dict(source='0'*40), dict(attempt=2),
                           dict(dll='0'*64), dict(oracle='0'*64)):
                gate.publish(root / 'mesh-run.json', dict(record, **change))
                self.assertEqual(gate.decision(mesh_plan, root)[0], 'repair')
            gate.publish(root / 'mesh-run.json', record)
            for name in ('mesh.log', 'oracles.log'):
                original = (root / name).read_bytes()
                (root / name).write_bytes(original + b' ')
                self.assertEqual(gate.decision(mesh_plan, root)[0], 'repair')
                (root / name).write_bytes(original)
            # GPU-EVIDENCE-PREVIEW-HOLD-WITHOUT-REFERENCE-1 (a): a request planned while no approved reference
            # existed holds only the preview case, typed, and only after its mesh and oracle evidence checks out.
            # This fixture is not laid out as scanner state, so the approved path's presence is fixed here;
            # the state-layout rows below exercise the real lookup.
            held_plan = dict(plan, cases=['mesh', 'preview'], preview_hold='PREVIEW_REFERENCE_ABSENT')
            with mock.patch.object(gate, '_reference_absent', return_value=True):
                for status in ('partial', 'measured'):
                    gate.publish(root / 'result.json', dict(run, cases=held_plan['cases'], status=status))
                    self.assertEqual(gate.decision(held_plan, root), ('held', 'PREVIEW_REFERENCE_ABSENT'))
                for name in ('mesh.log', 'oracles.log'):
                    original = (root / name).read_bytes()
                    (root / name).write_bytes(original + b' ')
                    self.assertEqual(gate.decision(held_plan, root)[0], 'repair', name)
                    (root / name).write_bytes(original)
                gate.publish(root / 'result.json', dict(run, cases=held_plan['cases'], status='failed'))
                self.assertEqual(gate.decision(held_plan, root)[0], 'repair')
                for bad in (dict(held_plan, preview_hold='PREVIEW_REFERENCE_MISSING'), dict(held_plan, preview_hold=True),
                            dict(held_plan, preview_hold=None), dict(held_plan, reference_sha256=HEX),
                            dict(held_plan, reference_sha256=[]), dict(held_plan, reference_sha256=None),
                            dict(held_plan, cases=['mesh'])):
                    with self.subTest(bad=bad):
                        gate.publish(root / 'result.json', dict(run, cases=bad['cases'], status='measured'))
                        self.assertEqual(gate.decision(bad, root)[0], 'repair')
            export_plan = dict(plan, cases=['export'])
            gate.publish(root / 'result.json', dict(run, cases=['export']))
            names = ['amaze-lossless-' + k for k in ('saved', 'off', 'sampled', 'resume', 'invalid', 'fresh')]
            names.extend(('amaze-uncompressed-saved', 'mean-lossless-saved', 'mean-uncompressed-saved'))
            rows = [dict(name=k + '-' + arm, seconds=10**309) for k in names for arm in ('cpu', 'cuda')]
            gate.publish(root / 'matrix.json', dict(rows=rows, identity=dict(
                source=SHA, exe=binding['exe'], dll=binding['dll'], clip=gate.CLIP_HASH, host='BACHELOR', attempt=1)))
            status, reason = gate.decision(export_plan, root)
            self.assertEqual(status, 'repair')
            self.assertIn('duration', reason)
            preview_plan = dict(plan, cases=['preview'])
            gate.publish(root / 'result.json', dict(run, cases=['preview'], status='partial'))
            self.assertIn('missing approved preview', gate.decision(preview_plan, root)[1])
            gate.publish(root / 'result.json', run)
            gate.publish(root / 'recon-manifest.json', dict(pair, sourceCommit='0'*40))
            self.assertEqual(gate.decision(plan, root)[0], 'repair')

    def test_pin_precedes_worker_and_survives_retry(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            state = root / 'state'
            ref = state / 'approved/bachelor/preview-reference.json'
            gate.publish(ref, {'fixture': 'first'})
            def git(*args):
                return subprocess.check_output(['git', '-c', 'user.name=Test', '-c', 'user.email=test@invalid',
                                                *args], cwd=root, timeout=15).decode().strip()
            git('init', '-q')
            git('commit', '--allow-empty', '-qm', 'base')
            base = git('rev-parse', 'HEAD')
            file = root / 'src/dualiso.c'
            file.parent.mkdir()
            file.write_text('fixture')
            git('add', 'src/dualiso.c')
            git('commit', '-qm', 'case')
            head = git('rev-parse', 'HEAD')
            trace = root / 'unexpected-scan-trace.log'
            (root / '.gitconfig').write_text(f'[trace2]\n eventTarget = "{trace.as_posix()}"\n')
            gate.scan(state, root, base, head)
            subprocess.run([sys.executable, '-B', str(ROOT / 'tools/factory/gpu_evidence.py'),
                            '--repo', str(root), '--state', str(state), '--base', head, '--head', head],
                           env=dict(os.environ, HOME=str(root), GIT_TRACE2_EVENT='0', GIT_TRACE=str(trace)),
                           check=True, capture_output=True, timeout=15)
            self.assertFalse(trace.exists())
            one = state / head / 'bachelor/1'
            plan = json.loads((one / 'request.json').read_text())
            self.assertEqual(plan['reference_sha256'], gate.digest(ref))
            self.assertNotIn('reference_sha256', json.loads(
                (state / head / 'ultra-magnus/1/request.json').read_text()))
            gate.publish(ref, {'fixture': 'different'})
            gate.publish(one / 'result.json', dict(plan, status='busy', running=False))
            gate.work(state)
            self.assertEqual(gate.digest(one.parent / '2' / ref.name), plan['reference_sha256'])

    # GPU-EVIDENCE-PREVIEW-HOLD-WITHOUT-REFERENCE-1: this path selects only the preview case.
    PREVIEW_ONLY = 'tools/profiling/dual-venue/legs/preview-leg.json'

    def _revisions(self, root, count):
        def git(*args):
            return subprocess.check_output(['git', '-c', 'user.name=Test', '-c', 'user.email=test@invalid',
                                            *args], cwd=root, timeout=15).decode().strip()
        git('init', '-q')
        git('commit', '--allow-empty', '-qm', 'base')
        heads = [git('rev-parse', 'HEAD')]
        leg = root / self.PREVIEW_ONLY
        leg.parent.mkdir(parents=True, exist_ok=True)
        for n in range(count):
            leg.write_text(str(n))
            git('add', self.PREVIEW_ONLY)
            git('commit', '-qm', 'revision %d' % n)
            heads.append(git('rev-parse', 'HEAD'))
        self.assertEqual(gate.affected([self.PREVIEW_ONLY]), ['preview'])
        return heads

    def _partial_preview_evidence(self, folder, plan):
        """What a worker records when the request carries no preview pin: partial, after its other checks."""
        gate.publish(folder / 'binding.json', dict(source=plan['source'], host=plan['host'], exe=HEX, dll=HEX, archive=HEX))
        gate.publish(folder / 'venue-stage-manifest.json', dict(sourceCommit=plan['source']))
        gate.publish(folder / 'result.json', dict(plan, status='partial', running=False, exe=HEX, dll=HEX,
                                                  buildManifestSha256=gate.digest(folder / 'venue-stage-manifest.json')))

    def test_absent_reference_holds_preview_without_a_repair_card_per_revision(self):
        # GPU-EVIDENCE-PREVIEW-HOLD-WITHOUT-REFERENCE-1 (a) and (b): two successive revisions planned while no
        # approved/<host>/preview-reference.json exists open zero REPAIR cards. Each revision is still planned
        # and dispatched as a BENCH, and each host keeps one standing held row naming every held revision.
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            state = root / 'state'
            heads = self._revisions(root, 2)
            for before, head in zip(heads, heads[1:]):
                gate.scan(state, root, before, head)
            jobs = gate.work(state)
            self.assertEqual(sorted((j['role'], j['plan']['source'], j['plan']['host']) for j in jobs),
                             sorted(('BENCH', h, host) for h in heads[1:] for host in gate.HOSTS))
            for job in jobs:
                folder = Path(job['folder'])
                (folder / (job['card'] + '.sent')).touch()
                self._partial_preview_evidence(folder, job['plan'])
            with mock.patch.object(gate, 'build_identity', return_value=dict(exe=HEX, dll=HEX)):
                first = gate.work(state)
                again = gate.work(state)
            self.assertEqual([j['card'] for j in first], [])
            self.assertEqual([j['card'] for j in again], [])
            for head in heads[1:]:
                for host in gate.HOSTS:
                    folder = state / head / host / '1'
                    plan = json.loads((folder / 'request.json').read_text())
                    self.assertEqual(plan, dict(gate.plan_for(head, [self.PREVIEW_ONLY], host),
                                                preview_hold='PREVIEW_REFERENCE_ABSENT'))
                    self.assertEqual(json.loads((folder / 'assessment.json').read_text()),
                                     dict(status='held', reason='PREVIEW_REFERENCE_ABSENT'))
            rows = sorted(p.relative_to(state).as_posix() for p in (state / 'held').rglob('*') if p.is_file())
            self.assertEqual(rows, sorted('held/%s/preview-reference-absent.json' % host for host in gate.HOSTS))
            for host in gate.HOSTS:
                self.assertEqual(json.loads((state / 'held' / host / 'preview-reference-absent.json').read_text()),
                                 dict(status='held', reason='PREVIEW_REFERENCE_ABSENT', host=host))

    def test_present_reference_plans_byte_identically(self):
        # GPU-EVIDENCE-PREVIEW-HOLD-WITHOUT-REFERENCE-1 (c): an approved reference keeps today's plan bytes.
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            state = root / 'state'
            heads = self._revisions(root, 1)
            refs = {}
            for host in gate.HOSTS:
                refs[host] = state / 'approved' / host / 'preview-reference.json'
                gate.publish(refs[host], {'fixture': host})
            gate.scan(state, root, heads[0], heads[1])
            for host in gate.HOSTS:
                folder = state / heads[1] / host / '1'
                expected = dict(gate.plan_for(heads[1], [self.PREVIEW_ONLY], host),
                                reference_sha256=hashlib.sha256(refs[host].read_bytes()).hexdigest())
                self.assertEqual((folder / 'request.json').read_bytes(),
                                 (json.dumps(expected, indent=2) + '\n').encode('utf-8'))
                self.assertEqual((folder / 'preview-reference.json').read_bytes(), refs[host].read_bytes())
            self.assertFalse((state / 'held').exists())
            self.assertEqual([j['role'] for j in gate.work(state)], ['BENCH', 'BENCH'])
            self.assertFalse((state / 'held').exists())

    def test_unreadable_or_malformed_reference_is_not_absent(self):
        # GPU-EVIDENCE-PREVIEW-HOLD-WITHOUT-REFERENCE-1 (d): only a reference that is provably not there is held.
        # Anything present keeps today's fail-closed route: a file is pinned as it is and a bad one routes to
        # REPAIR at assessment, a non-file plans without a pin and routes to REPAIR, and a read error stops
        # the scan before that host's request is written.
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            heads = self._revisions(root, 1)
            head = heads[1]
            for shape in ('malformed', 'directory', 'parent-is-file', 'unreadable'):
                with self.subTest(shape=shape):
                    state = root / ('state-' + shape)
                    ref = state / 'approved' / 'bachelor' / 'preview-reference.json'
                    if shape == 'malformed':
                        ref.parent.mkdir(parents=True)
                        ref.write_bytes(b'{"fixture": ')
                    elif shape == 'directory':
                        ref.mkdir(parents=True)
                    elif shape == 'parent-is-file':
                        ref.parent.parent.mkdir(parents=True)
                        ref.parent.write_bytes(b'not a directory')
                    else:
                        gate.publish(ref, {'fixture': 'bachelor'})
                    folder = state / head / 'bachelor' / '1'
                    if shape == 'unreadable':
                        real = gate._read_safe_bytes

                        def refuse(root_, target, *args, **kwargs):
                            if target == ref:
                                raise PermissionError(13, 'denied', str(target))
                            return real(root_, target, *args, **kwargs)
                        with mock.patch.object(gate, '_read_safe_bytes', side_effect=refuse):
                            with self.assertRaises(PermissionError):
                                gate.scan(state, root, heads[0], head)
                        self.assertFalse((folder / 'request.json').exists())
                        continue
                    gate.scan(state, root, heads[0], head)
                    plan = json.loads((folder / 'request.json').read_text())
                    expected = gate.plan_for(head, [self.PREVIEW_ONLY], 'bachelor')
                    if shape == 'malformed':
                        expected['reference_sha256'] = hashlib.sha256(ref.read_bytes()).hexdigest()
                    self.assertEqual(plan, expected)
                    self._partial_preview_evidence(folder, plan)
                    with mock.patch.object(gate, 'build_identity', return_value=dict(exe=HEX, dll=HEX)):
                        status, reason = gate.decision(plan, folder)
                        roles = {j['plan']['host']: j['role'] for j in gate.work(state)}
                    self.assertEqual(status, 'repair')
                    if shape != 'malformed':
                        self.assertIn('missing approved preview reference', reason)
                    self.assertEqual(roles['bachelor'], 'REPAIR')
                    self.assertFalse((state / 'held' / 'bachelor').exists())

    def _held_request(self, state, head, host='bachelor', **extra):
        plan = dict(gate.plan_for(head, [self.PREVIEW_ONLY], host), preview_hold='PREVIEW_REFERENCE_ABSENT', **extra)
        folder = state / head / host / '1'
        gate.publish(folder / 'request.json', plan)
        return folder, plan

    def test_r1_adversary_a1_hold_needs_the_approved_path_still_absent(self):
        """adversary ee0a6186 A1 (RED on ee0a6186): a hold marker alone suppressed REPAIR while the approved
        path was a directory throughout, and reference_sha256=[] passed as 'no pin'. The assessment now
        re-reads the approved path and holds only while it is still provably absent. adversary ad854b11 A5/A6
        (RED on ad854b11): a regular file there (an unreadable one, or one present throughout beside a forged
        hold) also suppressed REPAIR; any file now repairs, an approval since planning included."""
        with tempfile.TemporaryDirectory() as d:
            for shape in ('directory', 'parent-is-file', 'empty-pin', 'absent', 'approved-later', 'file-throughout'):
                with self.subTest(shape=shape):
                    state = Path(d) / shape
                    ref = state / 'approved' / 'bachelor' / 'preview-reference.json'
                    extra = dict(reference_sha256=[]) if shape == 'empty-pin' else {}
                    if shape == 'file-throughout':
                        gate.publish(ref, {'fixture': 'present before planning'})
                    folder, plan = self._held_request(state, 'a' * 40, **extra)
                    self._partial_preview_evidence(folder, plan)
                    if shape == 'directory':
                        ref.mkdir(parents=True)
                    elif shape == 'parent-is-file':
                        ref.parent.parent.mkdir(parents=True)
                        ref.parent.write_bytes(b'not a directory')
                    elif shape == 'approved-later':
                        gate.publish(ref, {'fixture': 'approved after planning'})
                    with mock.patch.object(gate, 'build_identity', return_value=dict(exe=HEX, dll=HEX)):
                        status, reason = gate.decision(plan, folder)
                        roles = [j['role'] for j in gate.work(state)]
                    if shape == 'absent':
                        self.assertEqual((status, reason), ('held', 'PREVIEW_REFERENCE_ABSENT'))
                        self.assertEqual(roles, [])
                        self.assertTrue((state / 'held/bachelor/preview-reference-absent.json').is_file())
                    else:
                        self.assertEqual(status, 'repair')
                        # An invalid request is a bad queue record: reconcile, as for any other malformed request.
                        self.assertEqual(roles, [] if shape == 'empty-pin' else ['REPAIR'])
                        self.assertEqual(json.loads((folder / 'assessment.json').read_text())['status'],
                                         'reconcile' if shape == 'empty-pin' else 'repair')
                        self.assertFalse((state / 'held').exists())

    def test_r1_adversary_a2_invalid_hold_is_refused_before_bench_admission_or_retry(self):
        """adversary ee0a6186 A2 (RED on ee0a6186): preview_hold=null was offered and admitted as a BENCH and a
        busy result retried; validation only ran once a partial receipt reached the preview check."""
        with tempfile.TemporaryDirectory() as d:
            sha = 'a' * 40
            for bad in (None, True, 'PREVIEW_REFERENCE_MISSING'):
                with self.subTest(bad=bad):
                    state = Path(d) / ('state-%s' % bad)
                    folder, plan = self._held_request(state, sha)
                    plan['preview_hold'] = bad
                    gate.publish(folder / 'request.json', plan)
                    request = folder / 'request.json'
                    with self.assertRaises(ValueError):
                        gate.check_bench_admission(request, gate.digest(request),
                                                   'GPU-BENCH-%s-BACHELOR-1' % sha[:12].upper(), state=state)
                    self.assertEqual(gate.work(state), [])
                    self.assertEqual(json.loads((folder / 'assessment.json').read_text())['status'], 'reconcile')
                    gate.publish(folder / 'result.json', dict(plan, status='busy', running=False))
                    self.assertEqual(gate.decision(plan, folder)[0], 'repair')
                    gate.work(state)
                    self.assertFalse((folder.parent / '2').exists())
            for bad in (dict(reference_sha256=None), dict(reference_sha256=HEX)):
                with self.subTest(bad=bad):
                    state = Path(d) / ('pin-%s' % bad['reference_sha256'])
                    folder, plan = self._held_request(state, sha, **bad)
                    self.assertEqual(gate.work(state), [])
                    self.assertEqual(gate.decision(plan, folder)[0], 'repair')

    def test_r1_adversary_a3_standing_row_is_fixed_and_a_failed_write_fails_the_tick(self):
        """adversary ee0a6186 A3 (RED on ee0a6186): a standing-row write error was swallowed. adversary ad854b11
        A2/A7/A8 (RED on ad854b11): the row's census could be rewritten incomplete (a request branch glob
        omitted) or older, and a failed replace left a per-PID temp file. The row is now fixed content,
        created once with no temp file and never rewritten; held revisions are their held assessments."""
        with tempfile.TemporaryDirectory() as d:
            state = Path(d) / 'state'
            first, second = 'a' * 40, 'b' * 40
            for head in (first, second):
                folder, plan = self._held_request(state, head)
                self._partial_preview_evidence(folder, plan)
            row = state / 'held/bachelor/preview-reference-absent.json'
            fixed = dict(status='held', reason='PREVIEW_REFERENCE_ABSENT', host='bachelor')
            real = gate._write_xb_pinned

            def refuse(path, data, root=None):
                if path == row:
                    raise PermissionError(13, 'sharing violation', str(path))
                return real(path, data, root=root)
            with mock.patch.object(gate, 'build_identity', return_value=dict(exe=HEX, dll=HEX)):
                with mock.patch.object(gate, '_write_xb_pinned', side_effect=refuse):
                    with self.assertRaises(PermissionError):
                        gate.work(state)
                self.assertFalse(row.exists())
                self.assertEqual(gate.work(state), [])
                self.assertEqual(json.loads(row.read_text()), fixed)
                self.assertEqual(sorted(p.name for p in row.parent.iterdir()), [row.name])
                before = (row.read_bytes(), row.stat().st_mtime_ns)
                self.assertEqual(gate.work(state), [])
                # A tick that sees no held request (an omitted branch) cannot shrink or rewrite the row.
                with mock.patch.object(Path, 'glob', return_value=iter(())):
                    self.assertEqual(gate.work(state), [])
                self.assertEqual((row.read_bytes(), row.stat().st_mtime_ns), before)
                self.assertEqual(sorted(p.name for p in row.parent.iterdir()), [row.name])
                for head in (first, second):
                    self.assertEqual(json.loads((state / head / 'bachelor/1/assessment.json').read_text()),
                                     dict(status='held', reason='PREVIEW_REFERENCE_ABSENT'))

    def test_r1_adversary_a4_a_parent_that_stops_being_a_directory_is_never_absent(self):
        """adversary ee0a6186 A4 (RED on ee0a6186): on Windows a lookup beneath a regular file raises
        FileNotFoundError with winerror 3 (ERROR_PATH_NOT_FOUND), which the helper read as proven absence.
        A plain miss is also re-checked: a parent replaced by a file after its own lookup is not absence."""
        class PathNotFound(FileNotFoundError):
            winerror = 3
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            heads = self._revisions(root, 1)
            for shape in ('winerror-3', 'parent-swapped'):
                with self.subTest(shape=shape):
                    state = root / ('state-' + shape)
                    ref = state / 'approved' / 'bachelor' / 'preview-reference.json'
                    ref.parent.mkdir(parents=True)
                    real = os.lstat

                    def in_helper():
                        frame = sys._getframe(1)
                        while frame is not None:
                            if frame.f_code.co_name in ('_reference_absent', '_reference_presence',
                                                        '_preview_reference_absent'):
                                return True
                            frame = frame.f_back
                        return False

                    def lstat(path, *args, **kwargs):
                        # Only the absence helper's own lookup of the reference meets the race.
                        if Path(path) == ref and in_helper():
                            if shape == 'winerror-3':
                                raise PathNotFound(2, 'The system cannot find the path specified', str(path))
                            if ref.parent.is_dir():
                                ref.parent.rmdir()
                                ref.parent.write_bytes(b'swapped in after the parent lookup')
                            raise FileNotFoundError(2, 'No such file', str(path))
                        return real(path, *args, **kwargs)
                    with mock.patch.object(gate.os, 'lstat', side_effect=lstat):
                        gate.scan(state, root, heads[0], heads[1])
                    plan = json.loads((state / heads[1] / 'bachelor/1/request.json').read_text())
                    self.assertNotIn('preview_hold', plan)
                    self.assertEqual(json.loads((state / heads[1] / 'ultra-magnus/1/request.json').read_text())
                                     ['preview_hold'], 'PREVIEW_REFERENCE_ABSENT')
                    if shape == 'parent-swapped':
                        ref.parent.unlink()
                        ref.parent.mkdir()
                    with mock.patch.object(gate.os, 'lstat', side_effect=lstat):
                        self.assertFalse(gate._reference_absent(state, ref))

    def test_r1_adversary_ad854b11_a3_parent_swapped_for_another_directory_is_not_absent(self):
        """adversary ad854b11 A3 (RED on ad854b11): after a plain miss at the reference, approved/bachelor was
        replaced by a different real directory holding a directory named preview-reference.json; the re-check
        only asked "still a directory", so the first answer read as absent and stamped a hold."""
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            heads = self._revisions(root, 1)
            state = root / 'state'
            ref = state / 'approved' / 'bachelor' / 'preview-reference.json'
            ref.parent.mkdir(parents=True)
            real = os.lstat
            swapped = []

            def lstat(path, *args, **kwargs):
                if Path(path) == ref and not swapped and _called_from('_reference_absent', '_reference_presence'):
                    swapped.append(True)
                    ref.parent.rename(ref.parent.with_name('bachelor-old'))
                    ref.mkdir(parents=True)
                    raise FileNotFoundError(2, 'No such file', str(path))
                return real(path, *args, **kwargs)
            with mock.patch.object(gate.os, 'lstat', side_effect=lstat):
                gate.scan(state, root, heads[0], heads[1])
            self.assertEqual(swapped, [True])
            self.assertNotIn('preview_hold', json.loads((state / heads[1] / 'bachelor/1/request.json').read_text()))

    def test_r1_adversary_ad854b11_a1_approval_after_a_hold_does_not_stop_the_scanner(self):
        """adversary ad854b11 A1 (RED on ad854b11): a held (unpinned) request replayed over the same range after
        a reference was approved failed the pin comparison, so every identical replay aborted before work()
        and the cursor never moved. Pass-1 advisory A5 is the same class for an unpinned legacy request."""
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            heads = self._revisions(root, 1)
            for legacy in (False, True):
                with self.subTest(legacy=legacy):
                    state = root / ('state-legacy' if legacy else 'state-held')
                    gate.scan(state, root, heads[0], heads[1])
                    request = state / heads[1] / 'bachelor/1/request.json'
                    if legacy:
                        plan = json.loads(request.read_text())
                        del plan['preview_hold']
                        gate.publish(request, plan)
                    before = request.read_bytes()
                    gate.publish(state / 'approved/bachelor/preview-reference.json', {'fixture': 'approved later'})
                    gate.scan(state, root, heads[0], heads[1])
                    self.assertEqual(request.read_bytes(), before)
                    self.assertFalse((request.parent / 'preview-reference.json').exists())
                    plan = json.loads(before)
                    self._partial_preview_evidence(request.parent, plan)
                    with mock.patch.object(gate, 'build_identity', return_value=dict(exe=HEX, dll=HEX)):
                        self.assertEqual(gate.decision(plan, request.parent)[0], 'repair')
            # A pinned request still refuses a changed approved reference, as before.
            state = root / 'state-pinned'
            gate.publish(state / 'approved/bachelor/preview-reference.json', {'fixture': 'first'})
            gate.scan(state, root, heads[0], heads[1])
            gate.publish(state / 'approved/bachelor/preview-reference.json', {'fixture': 'changed'})
            with self.assertRaisesRegex(ValueError, 'changed approved preview reference pin'):
                gate.scan(state, root, heads[0], heads[1])

    def test_r1_adversary_ad854b11_a4_every_request_reader_refuses_an_invalid_hold(self):
        """adversary ad854b11 A4 (RED on ad854b11): scan accepted an existing request with preview_hold=null, the
        shared validator accepted cases=["preview", null], and the preview module observer sampled a held
        request. The observer now refuses any request that carries preview_hold."""
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            heads = self._revisions(root, 1)
            state = root / 'state'
            gate.scan(state, root, heads[0], heads[1])
            request = state / heads[1] / 'bachelor/1/request.json'
            plan = json.loads(request.read_text())
            gate.publish(request, dict(plan, preview_hold=None))
            with self.assertRaisesRegex(ValueError, 'invalid preview hold'):
                gate.scan(state, root, heads[0], heads[1])
        held = dict(gate.plan_for(SHA, [self.PREVIEW_ONLY], 'bachelor'), preview_hold='PREVIEW_REFERENCE_ABSENT')
        self.assertTrue(gate._valid_preview_hold(held))
        for cases in (['preview', None], ['mesh', 'preview', None], ['preview', 'preview'], ['mesh']):
            with self.subTest(cases=cases):
                self.assertFalse(gate._valid_preview_hold(dict(held, cases=cases)))

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell module sampler")
    def test_r1_adversary_ad854b11_a4_module_observer_refuses_a_held_request(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ('MLVApp.exe', 'igpu_recon_cuda.dll', 'igpu_amaze_debayer_cuda.dll'):
                (root / name).write_bytes(name.encode())
            gate.publish(root / "binding.json", {})
            script = ROOT / "tools/factory/Write-GpuPreviewModules.ps1"
            command = """
$ErrorActionPreference = 'Stop'
$request = @{host=[Environment]::MachineName.ToLowerInvariant(); cases=@('preview'); attempt=1}
if ($env:HOLD -ne 'none') { $request['preview_hold'] = $(if ($env:HOLD -eq 'null') { $null } else { $env:HOLD }) }
$request | ConvertTo-Json | Set-Content (Join-Path $env:CASE_ROOT 'request.json')
function Get-Process {
    [CmdletBinding()]param([int]$Id)
    $loaded = @(Get-ChildItem -LiteralPath $env:CASE_ROOT -Filter '*.dll' |
        ForEach-Object { [pscustomobject]@{ ModuleName=$_.Name; FileName=$_.FullName } })
    $app = [pscustomobject]@{Id=$Id; HasExited=$false; Modules=$loaded
        MainModule=@{FileName=(Join-Path $env:CASE_ROOT 'MLVApp.exe')}}
    $app | Add-Member ScriptMethod Dispose {}
    $app
}
& $env:SAMPLER -RequestDir $env:CASE_ROOT -AppProcessId 12 -Scale 4 -Mode warm
"""
            path = root / 'preview-4-warm.modules.json'
            for hold in ('PREVIEW_REFERENCE_ABSENT', 'null', 'other', 'none'):
                with self.subTest(hold=hold):
                    proc = subprocess.run(['pwsh', '-NoProfile', '-Command', command],
                                          env=dict(os.environ, CASE_ROOT=tmp, SAMPLER=str(script), HOLD=hold),
                                          capture_output=True, timeout=20)
                    if hold == 'none':
                        self.assertEqual(proc.returncode, 0, proc.stderr)
                        self.assertTrue(path.exists())
                    else:
                        self.assertNotEqual(proc.returncode, 0)
                        self.assertIn(b'held', proc.stderr)
                        self.assertFalse(path.exists())

    @unittest.skipUnless(shutil.which('pwsh') and shutil.which('py'), 'Windows hub')
    def test_slot_rechecks_raw_predecessor_before_bench_launch(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            hub = root / '.claude-state/hub-autopilot'
            hub.mkdir(parents=True)
            state = root / 'scanner'
            first = state / SHA / 'bachelor/1'
            second = first.parent / '2'
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'bachelor')
            gate.publish(first / 'request.json', plan)
            gate.publish(first / 'result.json', dict(plan, status='busy', running=False))
            card = gate.work(state)[0]['card']
            marker = hub / 'launched'
            (hub / 'dispatch-perf-lane.ps1').write_text(
                'param($Card,$RunDir,$Profile,$TimeoutSec)\n'
                'Set-Content -LiteralPath "$PSScriptRoot/launched" -Value "$Card $Profile $TimeoutSec"')
            request = second / 'request.json'
            wrapper = ROOT / 'tools/factory/Invoke-GpuBenchDispatch.ps1'
            command = ['pwsh', '-NoProfile', '-File', str(wrapper), '-Repo', tmp, '-StateDir', str(state), '-Request', str(request),
                       '-RequestSha256', gate.digest(request), '-Card', card, '-RunDir', str(root / 'worker'),
                       '-TimeoutSec', '12600', '-Profile', 'measured-objective']

            def dispatch():
                return subprocess.run(command, capture_output=True, timeout=25)

            valid = dispatch()
            self.assertEqual(valid.returncode, 0, valid.stderr)
            self.assertEqual(marker.read_text().strip(), card + ' measured-objective 12600')
            marker.unlink()
            # Late history must stop the already queued worker even before a new scan.
            gate.publish(first / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', sourceCommit=SHA, venue='bachelor',
                chains=[dict(timedOut=True, killAttempted=True, terminationConfirmed=False)]))
            self.assertNotEqual(dispatch().returncode, 0)
            gate.work(state)
            self.assertNotEqual(dispatch().returncode, 0)
            self.assertFalse(marker.exists())
            (first / 'venue-baseline.json').unlink()
            gate.publish(second / 'result.json', dict(plan, attempt=2, status='busy', running=False))
            self.assertNotEqual(dispatch().returncode, 0)
            self.assertFalse(marker.exists())

    def test_retry_reference_failure_is_local_and_holds_existing_successors(self):
        with tempfile.TemporaryDirectory() as tmp:
            state = Path(tmp)
            folder = state / SHA / 'bachelor/1'
            ref = folder / 'preview-reference.json'
            gate.publish(ref, {'value': 'approved'})
            plan = dict(gate.plan_for(SHA, ['src/dualiso.c'], 'bachelor'), reference_sha256=gate.digest(ref))
            gate.publish(folder / 'request.json', plan)
            gate.publish(folder / 'result.json', dict(plan, status='busy', running=False))
            other = state / SHA / 'ultra-magnus/1'
            gate.publish(other / 'request.json', dict(plan, host='ultra-magnus', reference_sha256=None))
            retry = folder.parent / '2'
            ref.unlink()
            self.assertEqual([c['role'] for c in gate.work(state)], ['REPAIR', 'BENCH'])
            self.assertFalse((retry / 'request.json').exists())
            gate.publish(ref, {'value': 'approved'})
            self.assertEqual([c['role'] for c in gate.work(state)], ['BENCH', 'BENCH'])
            for target in (ref, retry / ref.name):
                gate.publish(target, {'value': 'changed'})
                self.assertEqual([c['role'] for c in gate.work(state)], ['REPAIR', 'BENCH'])
                self.assertEqual(json.loads((retry / 'assessment.json').read_text())['status'], 'held')
                gate.publish(target, {'value': 'approved'})

    def test_unresolved_venue_chain_preempts_retries_and_completed_rows(self):
        with tempfile.TemporaryDirectory() as tmp:
            state = Path(tmp)
            folder = state / SHA / 'bachelor/1'
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'bachelor')
            gate.publish(folder / 'request.json', plan)
            chain = dict(backend='cuda', timedOut=True, killAttempted=True)
            baseline = dict(schema='mlv-app/venue-baseline-result/v1', sourceCommit=SHA,
                            venue='bachelor', exitCode=3, measuredRows=1, reason='BASELINE_CAP_EXCEEDED')
            for status in ('busy', 'skipped', 'NO_MEASUREMENT', 'measured', 'partial', 'failed'):
                gate.publish(folder / 'result.json', dict(plan, status=status, running=False))
                for confirmation in (False, None):
                    with self.subTest(status=status, confirmed=confirmation):
                        chains = [dict(terminationConfirmed=None), dict(chain, terminationConfirmed=confirmation)]
                        gate.publish(folder / 'venue-baseline.json', dict(baseline, chains=chains))
                        self.assertEqual(gate.decision(plan, folder)[0], 'reconcile')
            jobs = gate.work(state)
            self.assertEqual([j['role'] for j in jobs], ['RECONCILE'])
            self.assertFalse((folder.parent / '2').exists())
            # The retry was queued before the prior worker's raw evidence returned.
            gate.publish(folder.parent / '2/request.json', dict(plan, attempt=2))
            self.assertEqual([j['role'] for j in gate.work(state)], ['RECONCILE'])
            gate.publish(folder / 'venue-stage-manifest.json', dict(sourceCommit=SHA))
            m_sha = gate.digest(folder / 'venue-stage-manifest.json')
            gate.publish(folder / 'result.json', dict(plan, status='busy', running=False, buildManifestSha256=m_sha))
            for stopped in (dict(chain, terminationConfirmed=True),
                            dict(timedOut=False, killAttempted=False, terminationConfirmed=None)):
                gate.publish(folder / 'venue-baseline.json',
                             dict(baseline, exitCode=0, measuredRows=0, reason='NO_MEASUREMENT',
                                  chains=[stopped], buildManifestSha256=m_sha))
                self.assertEqual(gate.decision(plan, folder)[0], 'retry')

    def test_zero_exit_unmeasured_and_build_only_do_not_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = gate.plan_for(SHA, ['tools/gpu/backend/dll_test.cpp'], 'bachelor')
            gate.publish(root / 'venue-stage-manifest.json', dict(sourceCommit=SHA))
            m_sha = gate.digest(root / 'venue-stage-manifest.json')
            gate.publish(root / 'result.json', dict(plan, status='measured', running=False,
                                                    exe=HEX, dll=HEX, buildManifestSha256=m_sha))
            gate.publish(root / 'binding.json', dict(source=SHA, host='bachelor', exe=HEX, dll=HEX))
            baseline = dict(schema='mlv-app/venue-baseline-result/v1', sourceCommit=SHA,
                            venue='bachelor', exitCode=0, measuredRows=0, reason='NO_MEASUREMENT',
                            chains=[{'terminationConfirmed': True}], buildManifestSha256=m_sha)
            gate.publish(root / 'venue-baseline.json', baseline)
            self.assertEqual(gate.assess(plan, root)[0], 'retry')
            baseline['chains'] = [{'terminationConfirmed': False}]
            gate.publish(root / 'venue-baseline.json', baseline)
            self.assertEqual(gate.assess(plan, root)[0], 'reconcile')
            gate.publish(root / 'venue-baseline.json', dict(baseline, chains=[], measuredRows=1, reason='OK'))
            gate.publish(root / 'recon-manifest.json', dict(reconBackendScript={
                'parityHarnessRequired': False, 'parityHarnessPassed': True, 'exitCode': 0}))
            self.assertEqual(gate.decision(plan, root)[0], 'reconcile')

    @unittest.skipUnless(shutil.which('pwsh') and shutil.which('py'), 'Windows hub')
    def test_watch_updates_cursor_only_after_rearm(self):
        with tempfile.TemporaryDirectory() as temp:
            repo = Path(temp)
            hub = repo / '.claude-state/hub-autopilot'
            hub.mkdir(parents=True)
            cursor = repo / '.claude-state/gpu-evidence/last-master'
            for args in (['init', '-q'], ['-c', 'user.name=Test', '-c', 'user.email=test@invalid',
                                            'commit', '--allow-empty', '-qm', 'base'],
                         ['update-ref', 'refs/remotes/fork/master', 'HEAD']):
                subprocess.run(['git', *args], cwd=repo, capture_output=True, check=True, timeout=15)
            helper = hub / 'Add-PendingAction.ps1'
            helper.write_text('exit 3')
            command = ['pwsh', '-NoProfile', '-File', str(ROOT / 'tools/factory/Invoke-GpuEvidence.ps1'),
                       '-Repo', temp, '-Watch', '-Dispatch']
            self.assertNotEqual(subprocess.run(command, capture_output=True, timeout=30).returncode, 0)
            self.assertFalse(cursor.exists())
            helper.write_text("""param($Id,$Run,$RunArgsB64,$NotBeforeUtc)
if (!$NotBeforeUtc -or $Id -notlike 'gpu-proof-*') { exit 3 }
[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($RunArgsB64))
""")
            trace = repo / 'unexpected-watch-trace.log'
            (repo / '.gitconfig').write_text(f'[trace2]\n perfTarget = "{trace.as_posix()}"\n')
            good = subprocess.run(command, capture_output=True, timeout=30,
                                  env=dict(os.environ, HOME=str(repo), GIT_TRACE2_PERF='0', GIT_TRACE2_EVENT=str(trace)))
            self.assertEqual(good.returncode, 0, good.stderr)
            self.assertFalse(trace.exists())
            self.assertIn(b'-Dispatch', good.stdout)
            self.assertEqual(cursor.read_text(), subprocess.check_output(
                ['git', 'rev-parse', 'HEAD'], cwd=repo, text=True, timeout=10).strip())
            cursor.with_name('paused').touch()
            helper.write_text('exit 3')
            self.assertIn(b'paused', subprocess.run(command, capture_output=True, timeout=30).stdout)

    @unittest.skipUnless(shutil.which('pwsh') and shutil.which('py'), 'Windows hub')
    def test_enqueue_confirm_then_deduplicate(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp)
            state = fake / 'scanner'
            hub = fake / '.claude-state/hub-autopilot'
            hub.mkdir(parents=True)
            gate.publish(hub / 'card-queue.json', dict(schema='mlv-app/card-queue/v1', rows=[]))
            plan = gate.plan_for(SHA, ['src/batch/BatchRunner.cpp'], 'bachelor')
            req = state / SHA / 'bachelor/1/request.json'
            gate.publish(req, plan)
            command = ['pwsh', '-NoProfile', '-File', str(ROOT / 'tools/factory/Invoke-GpuEvidence.ps1'),
                       '-Repo', tmp, '-StateDir', str(state)]
            helper = hub / 'Update-CardQueue.ps1'
            command.append('-Dispatch')
            preflight = fake / '.claude-state/fleet-runs/hub-tools/Test-DispatchPreflight.ps1'
            preflight.parent.mkdir(parents=True)
            preflight.write_text("exit 0")
            (hub / 'pending-actions.json').write_text("[]")
            (hub / 'Add-PendingAction.ps1').write_text("""param($Id,$Run,$RunArgsB64,[switch]$WhenSlotFree,$Trigger)
if (!$WhenSlotFree) { exit 3 }
$row=@{id=$Id;run=$Run;runArgs=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($RunArgsB64));status='pending';whenSlotFree=$WhenSlotFree.IsPresent}
ConvertTo-Json -InputObject @($row) | Set-Content "$PSScriptRoot/pending-actions.json"
Add-Content "$PSScriptRoot/calls" $Id
""")
            helper.write_text('exit 0')
            self.assertNotEqual(subprocess.run(command, capture_output=True, timeout=30).returncode, 0)
            self.assertFalse(list(req.parent.glob('*.sent')))
            helper.write_text("""param([switch]$NoGh,$Set,$State,$Kind,$Priority,$Origin,$Note)
@{schema='mlv-app/card-queue/v1';rows=@(@{card=$Set;notes=$Note})} |
 ConvertTo-Json -Depth 4 | Set-Content "$PSScriptRoot/card-queue.json"
""")
            for count in (1, 0):
                if count:
                    queued = subprocess.run(command[:-1], capture_output=True, timeout=30)
                    self.assertEqual(queued.returncode, 0, queued.stderr)
                    self.assertFalse(list(req.parent.glob('*.sent')))
                res = subprocess.run(command, capture_output=True, timeout=30)
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual(res.stdout.count(b'QUEUED GPU-'), count)
                self.assertEqual(len(list(req.parent.glob('*.sent'))), 1)
            # Reconciliation with an existing date-only action cannot prove a slot reservation.
            next(req.parent.glob('*.sent')).unlink()
            pending = hub / 'pending-actions.json'
            orig_rows = json.loads(pending.read_text(encoding='utf-8-sig'))
            self.assertEqual(Path(orig_rows[0]['run']).name, 'Invoke-GpuBenchDispatch.ps1')
            self.assertIn(gate.digest(req), orig_rows[0]['runArgs'])
            for mut in (
                dict(whenSlotFree=None, notBeforeUtc='2099-01-01T00:00:00Z'),
                dict(runArgs=orig_rows[0]['runArgs'].replace(gate.digest(req), '0' * 64)),
                dict(run=str(Path(orig_rows[0]['run']).with_name('dispatch-perf-lane.ps1'))),
                dict(status='completed'),
            ):
                rows = [dict(orig_rows[0])]
                for k, v in mut.items():
                    if v is None:
                        rows[0].pop(k, None)
                    else:
                        rows[0][k] = v
                gate.publish(pending, rows)
                refused = subprocess.run(command, capture_output=True, timeout=30)
                self.assertNotEqual(refused.returncode, 0)
                self.assertFalse(list(req.parent.glob('*.sent')))
            self.assertEqual(len((hub / 'calls').read_text().splitlines()), 1)
            self.assertEqual(len((list((fake / '.claude-state/fleet-runs').glob('lane-*/producer-prompt.md')))), 1)

    def test_parent_r5_hardening_a2_a4_a6_a11_a12(self):
        from tools.factory import gpu_fixture
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # A2: stale runDir / buildManifestSha256 / startedUtc in venue-baseline.json -> reconcile
            plan = gate.plan_for(SHA, ['tools/gpu/backend/dll_test.cpp'], 'bachelor')
            attempt_dir = root / SHA / 'bachelor/2'
            attempt_dir.mkdir(parents=True)
            gate.publish(attempt_dir / 'request.json', dict(plan, attempt=2))
            gate.publish(attempt_dir / 'result.json', dict(plan, attempt=2, status='busy', running=False,
                                                           startedAtUtc='2026-12-15T05:00:00Z'))
            gate.publish(attempt_dir / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', sourceCommit=SHA, venue='bachelor',
                runDir=str(root / SHA / 'bachelor/1'), exitCode=0, measuredRows=0, reason='NO_MEASUREMENT',
                chains=[dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]))
            self.assertEqual(gate.assess(dict(plan, attempt=2), attempt_dir)[0], 'reconcile')

            # A4: distinct harness/oracle required by bind(); vectors pinned when supplied
            mroot = root / 'mesh'
            mroot.mkdir()
            mplan = gate.plan_for(SHA, ['tools/gpu/backend/dll_test.cpp'], 'bachelor')
            gate.publish(mroot / 'request.json', mplan)
            exe = mroot / 'MLVApp.exe'
            exe.write_bytes(b'MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0')
            dll = mroot / 'igpu_recon_cuda.dll'
            dll.write_bytes(b'recon')
            debayer = mroot / 'igpu_amaze_debayer_cuda.dll'
            debayer.write_bytes(b'debayer')
            harness, oracle = mroot / 'dll_test.exe', mroot / 'pipeline_tests.exe'
            harness.write_bytes(b'harness')
            oracle.write_bytes(b'oracle')
            gate.publish(mroot / 'build-manifest.json', dict(
                head=SHA, describe=SHA, dirty=False, provenanceStampShaMatchesHead=True,
                provenanceStampSha=SHA, provenanceStampDirty=0, selfContained=True,
                sha256=gate.digest(exe), oracleSha256=gate.digest(oracle)))
            mpair = dict(
                schema='mlvapp.playback-attr-3-cuda-dll-pair-manifest.v1', sourceCommit=SHA,
                sourceArchiveSha256=HEX,
                files={dll.name: gate.digest(dll), debayer.name: gate.digest(debayer),
                       harness.name: gate.digest(harness)},
                reconBackendScript=dict(exitCode=0, parityHarnessRequired=True, parityHarnessPassed=True))
            gate.publish(mroot / 'recon-manifest.json', mpair)
            with self.assertRaisesRegex(ValueError, 'distinct'):
                gate.bind(mroot, exe, dll, HEX, harness, harness)
            with self.assertRaisesRegex(ValueError, 'missing clean stamp in harness'):
                gate.bind(mroot, exe, dll, HEX, harness, oracle)
            harness.write_bytes(b'harness|MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0')
            mpair['files'][harness.name] = gate.digest(harness)
            gate.publish(mroot / 'recon-manifest.json', mpair)
            with self.assertRaisesRegex(ValueError, 'missing clean stamp in oracle'):
                gate.bind(mroot, exe, dll, HEX, harness, oracle)

            # A6: reparse point under state rejected
            jroot = root / 'state'
            jroot.mkdir()
            sub = jroot / SHA / 'bachelor'
            sub.parent.mkdir(parents=True)
            real_target = root / 'live-target'
            real_target.mkdir()
            if os.name == 'nt':
                subprocess.run(['cmd', '/c', 'mklink', '/J', str(sub), str(real_target)],
                               check=True, capture_output=True)
                with self.assertRaisesRegex(ValueError, 'reparse'):
                    gate._reject_reparse_point(jroot, sub / '1')

            # A11: insufficient presentedFrames and creationTimeUtc mismatch rejected
            proot = root / 'preview'
            proot.mkdir()
            binding = dict(exe=HEX, dll='a'*64, debayer='b'*64)
            gate.publish(proot / 'binding.json', binding)
            prow = dict(scale=2, mode='aba', frames=3, cuda_frames=3)
            proc = dict(id=123, exitCode=0, timedOut=False, startedAtUtc='2026-11-19T07:00:00Z',
                        endedAtUtc='2026-11-19T07:00:10Z', creationTimeUtc='2026-11-19T07:00:00Z')
            gui = dict(process=proc, inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                       validation=dict(ok=True, presentedFrames=1))
            gate.publish(proot / 'preview-2-aba.receipt.json', gui)
            gate.publish(proot / 'preview-2-aba.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=1, scale=2, mode='aba',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z',
                processCreationTimeUtc='2026-11-19T07:00:00Z'))
            with self.assertRaisesRegex(ValueError, 'presented frames'):
                gate.check_modules(proot, binding, dict(source=SHA, host='bachelor', attempt=1), prow)

            # A12: gpu_fixture sets MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256
            src_text = (ROOT / 'tools/factory/gpu_fixture.py').read_text(encoding='utf-8')
            self.assertIn('MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256', src_text)

    def test_lying_request_and_identity_fields_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            state = root / 'state'
            folder = state / SHA / 'bachelor' / '1'
            plan = gate.plan_for(SHA, ['src/mlv/llrawproc/dualiso.c'], 'bachelor', attempt=1)
            gate.publish(folder / 'request.json', plan)
            req_hash = gate.digest(folder / 'request.json')
            good_card = f'GPU-BENCH-{SHA[:12].upper()}-BACHELOR-1'
            wrong_card = f'GPU-BENCH-{SHA[:12].upper()}-ULTRA-MAGNUS-1'
            with self.assertRaisesRegex(ValueError, 'bench request changed'):
                gate.check_bench_admission(folder / 'request.json', '0' * 64, good_card)
            with self.assertRaisesRegex(ValueError, 'wrong bench request'):
                gate.check_bench_admission(folder / 'request.json', req_hash, wrong_card)

            gate.publish(folder / 'result.json', dict(source='0' * 40, host='bachelor', attempt=1, cases=plan['cases'], status='busy', running=False))
            with self.assertRaisesRegex(ValueError, 'wrong request'):
                gate.assess(plan, folder)
            gate.publish(folder / 'result.json', dict(plan, host='ultra-magnus', status='busy', running=False))
            with self.assertRaisesRegex(ValueError, 'wrong request'):
                gate.assess(plan, folder)
            gate.publish(folder / 'result.json', dict(plan, cases=['mesh'], status='busy', running=False))
            with self.assertRaisesRegex(ValueError, 'wrong request'):
                gate.assess(plan, folder)
            gate.publish(folder / 'result.json', dict(plan, status='busy', running=False))
            gate.publish(folder / 'venue-baseline.json', dict(schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA))
            with self.assertRaisesRegex(ValueError, 'wrong venue baseline'):
                gate.assess(plan, folder)
            gate.publish(folder / 'venue-baseline.json', dict(schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit='0' * 40))
            with self.assertRaisesRegex(ValueError, 'wrong venue baseline source'):
                gate.assess(plan, folder)

            fx = root / 'fixture'
            fx.mkdir()
            binding = dict(source=SHA, exe=HEX, dll=HEX, host='bachelor')
            gate.publish(fx / 'matrix.json', dict(identity=dict(source=SHA, exe=HEX, dll=HEX, clip=gate.CLIP_HASH, host='ULTRA-MAGNUS'), rows=[]))
            with self.assertRaisesRegex(ValueError, 'build or host'):
                gate.fixture(fx, binding)
            gate.publish(fx / 'matrix.json', dict(identity=dict(source=SHA, exe=HEX, dll=HEX, clip='0' * 64, host='BACHELOR'), rows=[]))
            with self.assertRaisesRegex(ValueError, 'build or host'):
                gate.fixture(fx, binding)
            gate.publish(fx / 'matrix.json', dict(identity=dict(source=SHA, exe=HEX, dll=HEX, clip=gate.CLIP_HASH, host='BACHELOR', attempt=1), rows=[]))
            with self.assertRaisesRegex(ValueError, 'wrong attempt'):
                gate.fixture(fx, binding, attempt=2)
            gate.publish(fx / 'matrix.json', dict(identity=dict(source=SHA, exe=HEX, dll=HEX, clip=gate.CLIP_HASH, host='BACHELOR'), rows=[]))
            with self.assertRaisesRegex(ValueError, 'wrong attempt'):
                gate.fixture(fx, binding, attempt=1)

    def test_r4_adversary_hardening_gates(self):
        import struct
        from tools.factory import gpu_export_check as gec
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # 1. affected includes DecodeWorker / StretchFactors / GraphicsZoomView
            self.assertEqual(gate.affected(['platform/qt/DecodeWorker.cpp']), ['preview'])
            self.assertEqual(gate.affected(['platform/qt/StretchFactors.h']), ['preview'])
            # 2. unresolved termination without result.json -> reconcile
            pend = root / 'pending'
            gate.publish(pend / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA,
                chains=[dict(timedOut=True, killAttempted=True, terminationConfirmed=False)]))
            self.assertEqual(gate.assess(gate.plan_for(SHA, ['src/mlv/llrawproc/dualiso.c'], 'bachelor'), pend)[0], 'reconcile')
            # 3. embeddedCommit / dirty / scale mismatch in check_modules
            proot = root / 'p'
            proot.mkdir()
            binding = dict(exe=HEX, dll='a'*64, debayer='b'*64)
            gate.publish(proot / 'binding.json', binding)
            prow = dict(scale=2, mode='aba', frames=2, cuda_frames=2, actual_scale=2)
            proc = dict(id=123, exitCode=0, timedOut=False, startedAtUtc='2026-11-19T07:00:00Z', endedAtUtc='2026-11-19T07:00:10Z')
            mods = dict(binding, host='bachelor', pid=123, attempt=1, scale=2, mode='aba',
                        binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z')
            gate.publish(proot / 'preview-2-aba.modules.json', mods)
            for bad_exec, label in ((dict(sha256=HEX, embeddedCommit='0'*40, dirty=0), 'badCommit'),
                                    (dict(sha256=HEX, embeddedCommit=SHA, dirty=1), 'dirty1')):
                with self.subTest(case=label):
                    gate.publish(proot / 'preview-2-aba.receipt.json', dict(
                        process=proc, inputBindings=dict(executable=bad_exec),
                        validation=dict(ok=True, presentedFrames=3), log=dict(summary=dict(scale_active_last=2))))
                    with self.assertRaisesRegex(ValueError, 'preview process mismatch'):
                        gate.check_modules(proot, binding, dict(source=SHA, host='bachelor', attempt=1), prow)
            gate.publish(proot / 'preview-2-aba.receipt.json', dict(
                process=proc, inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                validation=dict(ok=True, presentedFrames=3), log=dict(summary=dict(scale_active_last=1))))
            with self.assertRaisesRegex(ValueError, 'scale mismatch'):
                gate.check_modules(proot, binding, dict(source=SHA, host='bachelor', attempt=1), prow)
            # 4. HOST line mismatch in verify_export
            long_log = '\n'.join([
                'HOST ULTRA-MAGNUS logical=20',
                'SOURCE ' + SHA,
                'ARTIFACT MLVApp.exe ' + HEX,
                'ARTIFACT igpu_recon_cuda.dll ' + HEX,
            ])
            with self.assertRaisesRegex(ValueError, 'wrong hardware'):
                gec.verify_export(long_log, {'frames': 16, 'host': 'bachelor', 'source': SHA, 'MLVApp.exe': HEX, 'igpu_recon_cuda.dll': HEX})
            # 5. Truncated DNG strip payload rejected by read_tags
            dng = root / 'bad.dng'
            ifd_off = 8
            entries = [
                (273, 4, 1, 512),     # StripOffsets past EOF
                (279, 4, 1, 4096),    # StripByteCounts
                (50718, 5, 2, 100),   # DefaultCropSize
                (50728, 5, 3, 116),   # AsShotNeutral
                (50730, 10, 1, 140),  # BaselineExposure
            ]
            buf = bytearray(200)
            struct.pack_into('<4sIH', buf, 0, b'II*\x00', ifd_off, len(entries))
            for idx, (t, k, n, o) in enumerate(entries):
                struct.pack_into('<HHII', buf, ifd_off + 2 + 12 * idx, t, k, n, o)
            for off in range(100, 148, 8):
                struct.pack_into('<II', buf, off, 1, 1)
            dng.write_bytes(bytes(buf))
            with self.assertRaisesRegex(ValueError, 'truncated DNG image strip'):
                read_tags(dng)
            # 6. check_mesh rejects PASSIVE
            bad_mesh = '\n'.join([
                '[dll_test] factory mesh 20 byte-identical repeats PASS',
                *(f'repeat 1920 x 512 hint={h} differs=0/20 peak=0 firstVsLast neq=0 hash={"0"*15}{h%2}' for h in range(3)),
                'message [dll_test] RESULT: PASSIVE',
            ])
            with self.assertRaisesRegex(ValueError, 'mesh harness'):
                gate.check_mesh(bad_mesh)
            # 7. Real dll_test footer accepted; prefixed or non-terminal PASS rejected
            real_mesh = '\n'.join([
                '[dll_test] factory mesh 20 byte-identical repeats PASS',
                *(f'repeat 1920 x 512 hint={h} differs=0/20 peak=0 firstVsLast neq=0 hash={"0"*15}{h%2}' for h in range(3)),
                '[dll_test] RESULT: PASS (0 LSB target, through the ABI)',
            ])
            gate.check_mesh(real_mesh)
            for bogus in (
                real_mesh.replace('[dll_test] RESULT: PASS (0 LSB target, through the ABI)', 'x [dll_test] RESULT: PASS'),
                real_mesh + '\ncleanup unfinished',
            ):
                with self.assertRaisesRegex(ValueError, 'mesh harness'):
                    gate.check_mesh(bogus)
            # 8. Header/IFD overlap in read_tags rejected
            struct.pack_into('<HHII', buf, ifd_off + 2, 273, 4, 1, 0)
            struct.pack_into('<HHII', buf, ifd_off + 14, 279, 4, 1, 4)
            dng.write_bytes(bytes(buf))
            with self.assertRaisesRegex(ValueError, 'truncated DNG image strip'):
                read_tags(dng)
            # 9. affected() includes focus pixel maps and GUI grading files
            self.assertEqual(gate.affected(['pixel_maps/80000301_1352x2188.fpm']), ['export', 'mesh', 'preview'])
            self.assertEqual(gate.affected(['platform/qt/Curves.cpp']), ['preview'])
            self.assertEqual(gate.affected(['platform/qt/HueVsDiagram.cpp']), ['preview'])
            self.assertEqual(gate.affected(['platform/qt/ReceiptSettings.cpp']), ['export', 'preview'])
            # 10. check_modules enforces exitObservedAtUtc and screenshot.capture.image
            prow_img = dict(prow, display_hash='f'*64, display_width=1920, display_height=1536)
            proc_exit = dict(proc, exitObservedAtUtc='2026-11-19T07:00:00Z')
            gate.publish(proot / 'preview-2-aba.receipt.json', dict(
                process=proc_exit, inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                validation=dict(ok=True, presentedFrames=3),
                screenshot=dict(capture=dict(image=dict(sha256='f'*64, width=1920, height=1536)))))
            with self.assertRaisesRegex(ValueError, 'preview process mismatch'):
                gate.check_modules(proot, binding, dict(source=SHA, host='bachelor', attempt=1), prow_img)
            gate.publish(proot / 'preview-2-aba.receipt.json', dict(
                process=proc, inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                validation=dict(ok=True, presentedFrames=3),
                screenshot=dict(capture=dict(image=dict(sha256='e'*64, width=1920, height=1536)))))
            with self.assertRaisesRegex(ValueError, 'screenshot hash mismatch'):
                gate.check_modules(proot, binding, dict(source=SHA, host='bachelor', attempt=1), prow_img)
            # 11. assess reconciles busy-with-OK-baseline, wrong runDir, and occupied mesh dir
            aroot = root / 'assess-edge'
            aplan = dict(source=SHA, host='bachelor', attempt=1, cases=['mesh'])
            (aroot).mkdir()
            (aroot / 'mesh.log').write_text('partial')
            self.assertEqual(gate.assess(aplan, aroot), ('reconcile', 'occupied request directory'))
            (aroot / 'mesh.log').unlink()
            gate.publish(aroot / 'result.json', dict(source=SHA, host='bachelor', attempt=1, cases=['mesh'],
                                                    status='busy', running=False, runDir=str(aroot)))
            gate.publish(aroot / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA,
                reason='OK', exitCode=0, measuredRows=1, runDir=str(aroot),
                chains=[dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]))
            self.assertEqual(gate.assess(aplan, aroot), ('reconcile', 'baseline disagrees with non-measurement status'))
            gate.publish(aroot / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA,
                reason='AGENT_BUSY', exitCode=20, runDir=str(root / 'other-dir'), chains=[]))
            self.assertEqual(gate.assess(aplan, aroot), ('reconcile', 'venue baseline runDir mismatch'))

    def test_r11_adversary_hardening_gates(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # 1. Boolean pid/exitCode, naive observedUtc, gpu_preview_frames credit, and 24-byte PNG rejected
            proot = root / 'preview'
            proot.mkdir()
            binding = dict(exe=HEX, dll='a' * 64, debayer='b' * 64)
            gate.publish(proot / 'binding.json', binding)
            plan = dict(source=SHA, host='bachelor', attempt=1)
            row = dict(scale=2, mode='no-readback', frames=3, cuda_frames=3,
                       display_hash='f' * 64, display_width=1920, display_height=1536)
            proc = dict(id=123, exitCode=0, timedOut=False, startedAtUtc='2026-11-19T07:00:00Z',
                        endedAtUtc='2026-11-19T07:00:10Z')
            app = dict(sha256=HEX, embeddedCommit=SHA, dirty=0)
            png_path = proot / 'shot.png'
            png_path.write_bytes(b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR' + struct.pack('>II', 1920, 1536))
            row['display_hash'] = hashlib.sha256(png_path.read_bytes()).hexdigest()
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=1, scale=2, mode='no-readback',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z'))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3),
                gpu_summary=dict(session=1, cpu_frames=0, gpu_preview_frames=0, gpu_recon_readback_frames=0,
                                 gpu_texture_readback_frames=0, gpu_texture_no_readback_frames=3),
                log=dict(summary=dict(session=1)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=1920, height=1536)))))
            with self.assertRaisesRegex(ValueError, 'preview screenshot file mismatch'):
                gate.check_modules(proot, binding, plan, row)
            # Valid IDAT+IEND PNG (2x2 RGB8) but missing gpu_summary for no-readback
            import zlib
            def _png_chunk(ctype, data):
                return struct.pack('>I4s', len(data), ctype) + data + struct.pack('>I', zlib.crc32(ctype + data) & 0xFFFFFFFF)
            ihdr = struct.pack('>IIBBBBB', 2, 2, 8, 2, 0, 0, 0)
            idat = zlib.compress(b'\x00' * 14, 1)
            real_png = b'\x89PNG\r\n\x1a\n' + _png_chunk(b'IHDR', ihdr) + _png_chunk(b'IDAT', idat) + _png_chunk(b'IEND', b'')
            png_path.write_bytes(real_png)
            row = dict(row, actual_scale=2, display_width=2, display_height=2, display_hash=hashlib.sha256(real_png).hexdigest())
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'missing preview gpu_summary'):
                gate.check_modules(proot, binding, plan, row)
            # Conflicting gpu_summary alias, cpu fallback, no-readback readback, and creationTimeUtc mismatch
            good_proc = dict(proc, creationTimeUtc='2026-11-19T07:00:00Z')
            good_mod = dict(binding, host='bachelor', pid=123, attempt=1, scale=2, mode='no-readback',
                            binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z',
                            processCreationTimeUtc='2026-11-19T07:00:00Z')
            good_gpu = dict(session=1, cpu_frames=0, gpu_preview_frames=0, gpu_recon_readback_frames=0,
                            gpu_texture_readback_frames=0, gpu_texture_no_readback_frames=3)
            gate.publish(proot / 'preview-2-no-readback.modules.json', good_mod)
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=good_proc, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3, scale=2),
                gpu_summary=dict(cpu_frames=3, gpu_preview_frames=0, gpu_recon_readback_frames=0,
                                 gpu_texture_readback_frames=0, gpu_texture_no_readback_frames=0),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'preview used cpu fallback'):
                gate.check_modules(proot, binding, plan, row)
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=good_proc, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3, scale=2),
                gpu_summary=dict(cpu_frames=0, gpu_preview_frames=0, gpu_recon_readback_frames=0,
                                 gpu_texture_readback_frames=3, gpu_texture_no_readback_frames=0),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'preview no-readback used readback'):
                gate.check_modules(proot, binding, plan, row)
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=good_proc, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3, scale=2),
                gpu_summary=good_gpu,
                log=dict(gpuSummary=dict(cpu_frames=3, gpu_preview_frames=0, gpu_recon_readback_frames=0,
                                         gpu_texture_readback_frames=0, gpu_texture_no_readback_frames=0)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'conflicting preview gpu_summary'):
                gate.check_modules(proot, binding, plan, row)
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=dict(proc, creationTimeUtc='2026-11-19T06:00:00Z'), inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3, scale=2),
                gpu_summary=good_gpu,
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'process creation identity mismatch'):
                gate.check_modules(proot, binding, plan, row)
            # Boolean pid rejected
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=True, attempt=1, scale=2, mode='no-readback',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z'))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=dict(proc, id=True), inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3),
                gpu_summary=good_gpu,
                log=dict(summary=dict(session=1, scale_active_last=2)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'preview process mismatch'):
                gate.check_modules(proot, binding, plan, row)
            # Naive timestamp rejected
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=1, scale=2, mode='no-readback',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01'))
            with self.assertRaisesRegex(ValueError, 'naive timestamp'):
                gate.check_modules(proot, binding, plan, row)
            # Incomplete gpu_summary, bool alias coercion, and bool modules.attempt rejected
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=1, scale=2, mode='no-readback',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z'))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3),
                gpu_summary=dict(gpu_texture_no_readback_frames=3),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'invalid preview gpu_summary count'):
                gate.check_modules(proot, binding, plan, row)
            # Receipt without validation.trace is rejected when row carries trace; matching trace is accepted
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=1, scale=2, mode='no-readback',
                processCreationTimeUtc='2026-11-19T07:00:00Z',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z'))
            proc_with_ct = dict(proc, creationTimeUtc='2026-11-19T07:00:00Z')
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc_with_ct, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3),
                gpu_summary=good_gpu,
                log=dict(summary=dict(session=1, scale_active_last=2)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'preview receipt trace mismatch'):
                gate.check_modules(proot, binding, plan, dict(row, trace=['A:17', 'B:17', 'A:17']))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc_with_ct, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3, trace=['A:17', 'B:17', 'A:17']),
                gpu_summary=good_gpu,
                log=dict(summary=dict(session=1, scale_active_last=2)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            gate.check_modules(proot, binding, plan, dict(row, trace=['A:17', 'B:17', 'A:17']))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc_with_ct, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3, trace=['A:17', 'B:17', 'Z:99']),
                gpu_summary=good_gpu,
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'preview receipt trace mismatch'):
                gate.check_modules(proot, binding, plan, dict(row, trace=['A:17', 'B:17', 'A:17']))
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=1, scale=2, mode='no-readback',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z'))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3),
                gpu_summary=good_gpu,
                log=dict(gpuSummary=dict(good_gpu, cpu_frames=False)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'invalid preview gpu_summary count'):
                gate.check_modules(proot, binding, plan, row)
            # Receipt without validation.trace is rejected when row carries trace; matching trace is accepted
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=1, scale=2, mode='no-readback',
                processCreationTimeUtc='2026-11-19T07:00:00Z',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z'))
            proc_with_ct = dict(proc, creationTimeUtc='2026-11-19T07:00:00Z')
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc_with_ct, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3),
                gpu_summary=good_gpu,
                log=dict(summary=dict(session=1, scale_active_last=2)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'preview receipt trace mismatch'):
                gate.check_modules(proot, binding, plan, dict(row, trace=['A:17', 'B:17', 'A:17']))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc_with_ct, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3, trace=['A:17', 'B:17', 'A:17']),
                gpu_summary=good_gpu,
                log=dict(summary=dict(session=1, scale_active_last=2)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            gate.check_modules(proot, binding, plan, dict(row, trace=['A:17', 'B:17', 'A:17']))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc_with_ct, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3, trace=['A:17', 'B:17', 'Z:99']),
                gpu_summary=good_gpu,
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            with self.assertRaisesRegex(ValueError, 'preview receipt trace mismatch'):
                gate.check_modules(proot, binding, plan, dict(row, trace=['A:17', 'B:17', 'A:17']))
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=1, scale=2, mode='no-readback',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z'))
            gate.publish(proot / 'preview-2-no-readback.receipt.json', dict(
                process=proc, inputBindings=dict(executable=app),
                validation=dict(ok=True, presentedFrames=3),
                gpu_summary=good_gpu,
                log=dict(summary=dict(session=1, scale_active_last=2)),
                screenshot=dict(capture=dict(outputPath=str(png_path),
                                             image=dict(sha256=row['display_hash'], width=2, height=2)))))
            gate.publish(proot / 'preview-2-no-readback.modules.json', dict(
                binding, host='bachelor', pid=123, attempt=True, scale=2, mode='no-readback',
                binding=gate.digest(proot / 'binding.json'), observedUtc='2026-11-19T07:00:01Z'))
            with self.assertRaisesRegex(ValueError, 'preview process mismatch'):
                gate.check_modules(proot, binding, plan, row)
            # 2. Busy status with occupied preview dir or fixture profile returns reconcile; bool attempt rejected
            bdir = root / 'busy-preview'
            bdir.mkdir()
            bplan = dict(source=SHA, host='bachelor', attempt=1, cases=['preview'])
            gate.publish(bdir / 'result.json', dict(bplan, status='busy', running=False))
            (bdir / 'preview-2-no-readback.modules.json').write_text('{}')
            self.assertEqual(gate.assess(bplan, bdir), ('reconcile', 'occupied request directory'))
            (bdir / 'preview-2-no-readback.modules.json').unlink()
            (bdir / 'mean-uncompressed-saved-cuda.json').write_text('{}')
            self.assertEqual(gate.assess(bplan, bdir), ('reconcile', 'occupied request directory'))
            (bdir / 'mean-uncompressed-saved-cuda.json').unlink()
            (bdir / 'MEAN-UNCOMPRESSED-SAVED-CUDA.JSON').write_text('{}')
            self.assertEqual(gate.assess(bplan, bdir), ('reconcile', 'occupied request directory'))
            (bdir / 'MEAN-UNCOMPRESSED-SAVED-CUDA.JSON').unlink()
            (bdir / 'mean-uncompressed-saved-cuda').mkdir()
            self.assertEqual(gate.assess(bplan, bdir), ('reconcile', 'occupied request directory'))
            (bdir / 'mean-uncompressed-saved-cuda').rmdir()
            gate.publish(bdir / 'result.json', dict(bplan, attempt=True, status='busy', running=False))
            with self.assertRaisesRegex(ValueError, 'wrong request'):
                gate.assess(bplan, bdir)
            gate.publish(bdir / 'build-manifest.json', dict(
                head=SHA, describe=SHA, provenanceStampSha=SHA, dirty=False, provenanceStampDirty=0,
                provenanceStampShaMatchesHead=True, selfContained=True, sha256=HEX))
            gate.publish(bdir / 'recon-manifest.json', dict(
                schema='mlvapp.playback-attr-3-cuda-dll-pair-manifest.v1',
                sourceCommit=SHA, sourceArchiveSha256=HEX,
                reconBackendScript=dict(exitCode=False, parityHarnessRequired=True, parityHarnessPassed=True),
                files={'igpu_recon_cuda.dll': HEX, 'igpu_amaze_debayer_cuda.dll': HEX}))
            with self.assertRaisesRegex(ValueError, 'parity not required or failed'):
                gate.build_identity(bplan, bdir, HEX)
            gate.publish(bdir / 'recon-manifest.json', dict(
                schema='mlvapp.playback-attr-3-cuda-dll-pair-manifest.v1',
                sourceCommit=SHA, sourceArchiveSha256=HEX,
                reconBackendScript=dict(exitCode=0, parityHarnessRequired=True, parityHarnessPassed=True),
                files={'igpu_recon_cuda.dll': HEX, 'igpu_amaze_debayer_cuda.dll': HEX}))
            gate.publish(bdir / 'binding.json', dict(gate.build_identity(bplan, bdir, HEX), archive=HEX))
            gate.publish(bdir / 'result.json', dict(bplan, exe='0' * 64, dll=HEX, status='measured', running=False))
            with self.assertRaisesRegex(ValueError, 'source or binary mismatch'):
                gate.assess(bplan, bdir)
            gate.publish(bdir / 'result.json', dict(bplan, exe=HEX, dll='0' * 64, status='measured', running=False))
            with self.assertRaisesRegex(ValueError, 'source or binary mismatch'):
                gate.assess(bplan, bdir)
            for fname in ('build-manifest.json', 'recon-manifest.json', 'binding.json'):
                (bdir / fname).unlink()
            # venue-baseline buildManifestSha256 and startedUtc mismatches
            vdir = root / 'vbase'
            vdir.mkdir()
            gate.publish(vdir / 'result.json', dict(bplan, status='busy', running=False,
                                                    startedAtUtc='2026-12-15T05:00:00Z', buildManifestSha256='a' * 64))
            gate.publish(vdir / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA,
                reason='AGENT_BUSY', exitCode=20, buildManifestSha256='b' * 64, chains=[]))
            self.assertEqual(gate.assess(bplan, vdir), ('reconcile', 'venue baseline build mismatch'))
            gate.publish(vdir / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA,
                reason='AGENT_BUSY', exitCode=20, startedUtc='2026-12-15T04:00:00Z', chains=[]))
            self.assertEqual(gate.assess(bplan, vdir), ('reconcile', 'stale venue baseline timestamp'))
            # PR 1098 r2 (adversary 6f597941 A5, RED on 2867d664): the runbook's busy receipt has no result.startedAtUtc, and
            # a confirmed pre-launch AGENT_BUSY baseline (exit 20, startedUtc only) retries; a measured claim still reconciles.
            gate.publish(vdir / 'result.json', dict(bplan, status='busy', running=False))
            self.assertEqual(gate.assess(bplan, vdir), ('retry' if bplan['attempt'] < 3 else 'escalate', 'busy'))
            gate.publish(vdir / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', reason='AGENT_BUSY', exitCode=20,
                detail='busy', startedUtc='2026-12-19T14:00:00.0000000Z', finishedUtc='2026-12-19T14:00:01.0000000Z'))
            self.assertEqual(gate.assess(bplan, vdir), ('retry' if bplan['attempt'] < 3 else 'escalate', 'busy'))
            gate.publish(vdir / 'result.json', dict(bplan, status='measured', running=False))
            gate.publish(vdir / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA, reason='OK', exitCode=0,
                measuredRows=3, startedUtc='2026-12-19T14:00:00Z', chains=[dict(timedOut=False, killAttempted=False)]))
            self.assertEqual(gate.assess(bplan, vdir), ('reconcile', 'incomplete venue baseline timestamp'))
            gate.publish(vdir / 'result.json', dict(bplan, status='busy', running=False))
            gate.publish(vdir / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA,
                reason='AGENT_BUSY', exitCode=20.0, measuredRows=0, chains=[]))
            with self.assertRaisesRegex(ValueError, 'invalid baseline'):
                gate.assess(bplan, vdir)
            gate.publish(vdir / 'result.json', dict(bplan, status='measured', running=False))
            gate.publish(vdir / 'venue-baseline.json', dict(
                schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA,
                reason='NO_MEASUREMENT', exitCode=0, measuredRows=5,
                chains=[dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]))
            self.assertEqual(gate.assess(bplan, vdir), ('reconcile', 'baseline disagrees with non-measurement status'))
            for bad_exit, bad_rows in ((False, 1), (0, True), (0, 1.0)):
                gate.publish(vdir / 'venue-baseline.json', dict(
                    schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA,
                    reason='OK', exitCode=bad_exit, measuredRows=bad_rows,
                    chains=[dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]))
                with self.assertRaisesRegex(ValueError, 'invalid baseline'):
                    gate.assess(bplan, vdir)
            # check_bench_admission & work folder mismatch
            adm = root / SHA / 'bachelor/1'
            adm.mkdir(parents=True)
            req_p = adm / 'request.json'
            gate.publish(req_p, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh']))
            with self.assertRaisesRegex(ValueError, 'wrong bench request'):
                gate.check_bench_admission(req_p, gate.digest(req_p), f'GPU-BENCH-{SHA[:12].upper()}-BACHELOR-1')
            # 3. Truncated 1920x1536 uncompressed DNG and compression mismatch rejected by read_tags
            dng = root / 'trunc1920.dng'
            entries = [(256, 4, 1, 1920), (257, 4, 1, 1536), (258, 3, 1, 16), (259, 3, 1, 1),
                       (273, 4, 1, 200), (279, 4, 1, 1), (50718, 5, 2, 120), (50728, 5, 3, 136), (50730, 10, 1, 160)]
            buf = bytearray(201)
            struct.pack_into('<4sIH', buf, 0, b'II*\x00', 8, len(entries))
            for idx, (tag, kind, cnt, val) in enumerate(entries):
                struct.pack_into('<HHII', buf, 10 + 12 * idx, tag, kind, cnt, val)
            for off in (120, 128, 136, 144, 152, 160):
                struct.pack_into('<ii', buf, off, 1, 2)
            dng.write_bytes(buf)
            with self.assertRaisesRegex(ValueError, 'truncated DNG image strip'):
                read_tags(dng)
            struct.pack_into('<I', buf, 10 + 12 * 3 + 8, 7)
            dng.write_bytes(buf)
            with self.assertRaisesRegex(ValueError, 'unexpected DNG compression'):
                read_tags(dng, expected_compression=1)
            with self.assertRaisesRegex(ValueError, 'invalid lossless JPEG DNG strip'):
                read_tags(dng, expected_compression=7)
            with self.assertRaisesRegex(ValueError, 'unexpected DNG width'):
                read_tags(dng, expected_compression=7, expected_width=1808, expected_height=2268, expected_bps=16)
            # Valid lossless JPEG strip extending past 65536 bytes is accepted; FF D8 00 00 FF D9 and duplicate width rejected
            bad_lj92 = root / 'bad_lj92.dng'
            bad_buf = bytearray(206)
            bad_buf[:200] = buf[:200]
            struct.pack_into('<I', bad_buf, 10 + 12 * 5 + 8, 6)
            bad_buf[200:206] = b'\xff\xd8\x00\x00\xff\xd9'
            bad_lj92.write_bytes(bad_buf)
            with self.assertRaisesRegex(ValueError, 'invalid lossless JPEG DNG strip'):
                read_tags(bad_lj92, expected_compression=7, expected_width=1920, expected_height=1536, expected_bps=16)
            small_sof3 = struct.pack('>BHHBBBBB', 16, 1, 1, 1, 0, 0x11, 0, 1)
            small_sos = b'\x01\x00\x00\x01\x10\x01\x00\x00'
            small_hdr = b'\xff\xd8\xff\xc3' + struct.pack('>H', 2 + len(small_sof3)) + small_sof3 + b'\xff\xda' + struct.pack('>H', 2 + len(small_sos)) + small_sos + b'\xff\xd9'
            small_buf = bytearray(200 + len(small_hdr))
            small_buf[:200] = buf[:200]
            struct.pack_into('<I', small_buf, 10 + 12 * 5 + 8, len(small_hdr))
            small_buf[200:200 + len(small_hdr)] = small_hdr
            bad_lj92.write_bytes(small_buf)
            with self.assertRaisesRegex(ValueError, 'invalid lossless JPEG DNG strip'):
                read_tags(bad_lj92, expected_compression=7, expected_width=1920, expected_height=1536, expected_bps=16)
            big_dng = root / 'big_lj92.dng'
            dht = b'\x00\x01' + b'\x00' * 15 + b'\x00'
            sof3 = struct.pack('>BHHBBBB', 16, 768, 3840, 1, 0, 0x11, 0)
            sos = b'\x01\x00\x00\x06\x00\x00'
            lj92_hdr = b'\xff\xd8\xff\xc4' + struct.pack('>H', 2 + len(dht)) + dht + b'\xff\xc3' + struct.pack('>H', 2 + len(sof3)) + sof3 + b'\xff\xda' + struct.pack('>H', 2 + len(sos)) + sos
            big_cnt = len(lj92_hdr) + 368640 + 2
            big_buf = bytearray(200 + big_cnt)
            big_buf[:200] = buf[:200]
            struct.pack_into('<I', big_buf, 10 + 12 * 5 + 8, big_cnt)
            trunc_sof3 = b'\xff\xd8\xff\xc3' + struct.pack('>H', 9) + sof3[:7] + b'\xff\xda' + struct.pack('>H', 2 + len(sos)) + sos + b'\xff\xd9'
            trunc_buf = bytearray(200 + len(trunc_sof3))
            trunc_buf[:200] = buf[:200]
            struct.pack_into('<I', trunc_buf, 10 + 12 * 5 + 8, len(trunc_sof3))
            trunc_buf[200:200 + len(trunc_sof3)] = trunc_sof3
            bad_lj92.write_bytes(trunc_buf)
            with self.assertRaisesRegex(ValueError, 'invalid lossless JPEG DNG strip'):
                read_tags(bad_lj92, expected_compression=7, expected_width=1920, expected_height=1536, expected_bps=16)
            two_comp_dht = dht + b'\x01\x01' + b'\x00' * 15 + b'\x00'
            two_comp_sof3 = struct.pack('>BHHBBBBBBB', 16, 1536, 960, 2, 0, 0x11, 0, 1, 0x11, 0)
            two_comp_sos = b'\x02\x00\x00\x01\x10\x01\x00\x00'
            two_comp_hdr = b'\xff\xd8\xff\xc4' + struct.pack('>H', 2 + len(two_comp_dht)) + two_comp_dht + b'\xff\xc3' + struct.pack('>H', 2 + len(two_comp_sof3)) + two_comp_sof3 + b'\xff\xda' + struct.pack('>H', 2 + len(two_comp_sos)) + two_comp_sos
            two_comp_cnt = len(two_comp_hdr) + 368640 + 2
            two_comp_buf = bytearray(200 + two_comp_cnt)
            two_comp_buf[:200] = buf[:200]
            struct.pack_into('<I', two_comp_buf, 10 + 12 * 5 + 8, two_comp_cnt)
            two_comp_buf[200:200 + len(two_comp_hdr)] = two_comp_hdr
            two_comp_buf[200 + two_comp_cnt - 2:200 + two_comp_cnt] = b'\xff\xd9'
            bad_lj92.write_bytes(two_comp_buf)
            with self.assertRaisesRegex(ValueError, 'invalid lossless JPEG DNG strip'):
                read_tags(bad_lj92, expected_compression=7, expected_width=1920, expected_height=1536, expected_bps=16)
            big_buf[200:200 + len(lj92_hdr)] = lj92_hdr
            big_buf[200 + big_cnt - 2:200 + big_cnt] = b'\xff\xd9'
            big_dng.write_bytes(big_buf)
            self.assertEqual(len(read_tags(big_dng, expected_compression=7, expected_width=1920, expected_height=1536, expected_bps=16)), 3)
            # Real liblj92 dng.c layout: (2W, H/2, comps=1, Ss=6)
            lj_dng = root / 'lj92_real_1808x2268.dng'
            lj_dht = b'\x00\x01' + b'\x00' * 15 + b'\x00'
            lj_sof3 = struct.pack('>BHHBBBB', 16, 1134, 3616, 1, 0, 0x11, 0)
            lj_sos = b'\x01\x00\x00\x06\x00\x00'
            lj_hdr = b'\xff\xd8\xff\xc4' + struct.pack('>H', 2 + len(lj_dht)) + lj_dht + b'\xff\xc3' + struct.pack('>H', 2 + len(lj_sof3)) + lj_sof3 + b'\xff\xda' + struct.pack('>H', 2 + len(lj_sos)) + lj_sos
            lj_cnt = len(lj_hdr) + (3616 * 1134 // 8) + 2
            lj_buf = bytearray(200 + lj_cnt)
            lj_buf[:200] = buf[:200]
            struct.pack_into('<I', lj_buf, 10 + 8, 1808)
            struct.pack_into('<I', lj_buf, 10 + 12 * 1 + 8, 2268)
            struct.pack_into('<I', lj_buf, 10 + 12 * 5 + 8, lj_cnt)
            lj_buf[200:200 + len(lj_hdr)] = lj_hdr
            lj_buf[200 + lj_cnt - 2:200 + lj_cnt] = b'\xff\xd9'
            lj_dng.write_bytes(lj_buf)
            self.assertEqual(len(read_tags(lj_dng, expected_compression=7, expected_width=1808, expected_height=2268, expected_bps=16)), 3)
            # Non-zero-entropy real-size (3616x1134, Nf=1) strip must stay O(B), not O(B^2).
            nz_dng = root / 'lj92_real_nonzero_1808x2268.dng'
            nz_dht = b'\x00\x01\x01' + b'\x00' * 14 + b'\x00\x01'
            nz_hdr = b'\xff\xd8\xff\xc4' + struct.pack('>H', 2 + len(nz_dht)) + nz_dht + b'\xff\xc3' + struct.pack('>H', 2 + len(lj_sof3)) + lj_sof3 + b'\xff\xda' + struct.pack('>H', 2 + len(lj_sos)) + lj_sos
            nz_payload_len = 3616 * 1134 * 3 // 8
            nz_cnt = len(nz_hdr) + nz_payload_len + 2
            nz_buf = bytearray(200 + nz_cnt)
            nz_buf[:200] = lj_buf[:200]
            struct.pack_into('<I', nz_buf, 10 + 12 * 5 + 8, nz_cnt)
            nz_buf[200:200 + len(nz_hdr)] = nz_hdr
            nz_buf[200 + len(nz_hdr):200 + len(nz_hdr) + nz_payload_len] = b'\x92\x49\x24' * (3616 * 1134 // 8)
            nz_buf[200 + nz_cnt - 2:200 + nz_cnt] = b'\xff\xd9'
            nz_dng.write_bytes(nz_buf)
            import time
            t0 = time.monotonic()
            self.assertEqual(len(read_tags(nz_dng, expected_compression=7, expected_width=1808, expected_height=2268, expected_bps=16)), 3)
            self.assertLess(time.monotonic() - t0, 15.0)
            # TB-01 scaling regression (n, 2n, 4n) for short-code, long-code (>8b), and stuffed-byte strips.
            def _make_strip_dng(dng_path, h_rows, dht_bytes, payload_bytes):
                sof = struct.pack('>BHHBBBB', 16, h_rows, 3616, 1, 0, 0x11, 0)
                hdr = b'\xff\xd8\xff\xc4' + struct.pack('>H', 2 + len(dht_bytes)) + dht_bytes + b'\xff\xc3' + struct.pack('>H', 2 + len(sof)) + sof + b'\xff\xda' + struct.pack('>H', 2 + len(lj_sos)) + lj_sos
                cnt = len(hdr) + len(payload_bytes) + 2
                buf_s = bytearray(200 + cnt)
                buf_s[:200] = lj_buf[:200]
                struct.pack_into('<I', buf_s, 10 + 12 * 1 + 8, h_rows * 2)
                struct.pack_into('<I', buf_s, 10 + 12 * 5 + 8, cnt)
                buf_s[200:200 + len(hdr)] = hdr
                buf_s[200 + len(hdr):200 + len(hdr) + len(payload_bytes)] = payload_bytes
                buf_s[200 + cnt - 2:200 + cnt] = b'\xff\xd9'
                dng_path.write_bytes(buf_s)
            long_dht = b'\x00\x01' + b'\x00' * 7 + b'\x01' + b'\x00' * 7 + b'\x01\x00'
            stuf_dht = b'\x00\x01\x01' + b'\x00' * 14 + b'\x08\x00'
            stuf_blk = bytes((0x7F, 0xBF, 0xDF, 0xEF, 0xF7, 0xFB, 0xFD, 0xFE, 0xFF, 0x00))
            for cls_name, cls_dht, blk in (
                ('short', nz_dht, b'\x92\x49\x24'),
                ('long', long_dht, b'\x80\x40\x20\x10\x08\x04\x02\x01\x00'),
                ('stuffed', stuf_dht, stuf_blk),
            ):
                times = []
                for h_rows in (144, 288, 576):
                    p_dng = root / f'scale_{cls_name}_{h_rows}.dng'
                    _make_strip_dng(p_dng, h_rows, cls_dht, blk * (3616 * h_rows // 8))
                    ts = time.monotonic()
                    self.assertEqual(len(read_tags(p_dng, expected_compression=7, expected_width=1808, expected_height=h_rows * 2, expected_bps=16)), 3)
                    times.append(time.monotonic() - ts)
                self.assertLessEqual(times[2], 8.0 * max(times[0], 0.05), f'{cls_name} non-linear: {times}')
            dup_dng = root / 'dup_width.dng'
            dup_entries = [(256, 4, 1, 1), (256, 4, 1, 1920), (257, 4, 1, 1536), (258, 3, 1, 16), (259, 3, 1, 7),
                           (273, 4, 1, 220), (279, 4, 1, big_cnt), (50718, 5, 2, 132), (50728, 5, 3, 148), (50730, 10, 1, 172)]
            dup_buf = bytearray(220 + big_cnt)
            struct.pack_into('<4sIH', dup_buf, 0, b'II*\x00', 8, len(dup_entries))
            for idx, (tag, kind, cnt, val) in enumerate(dup_entries):
                struct.pack_into('<HHII', dup_buf, 10 + 12 * idx, tag, kind, cnt, val)
            for off in (132, 140, 148, 156, 164, 172):
                struct.pack_into('<ii', dup_buf, off, 1, 2)
            dup_buf[220:220 + len(lj92_hdr)] = lj92_hdr
            dup_buf[220 + big_cnt - 2:220 + big_cnt] = b'\xff\xd9'
            dup_dng.write_bytes(dup_buf)
            with self.assertRaisesRegex(ValueError, 'duplicate DNG image width'):
                read_tags(dup_dng, expected_compression=7, expected_width=1920, expected_height=1536, expected_bps=16)
            struct.pack_into('<HHII', dup_buf, 10, 256, 4, 1, 1920)
            struct.pack_into('<HHII', dup_buf, 22, 256, 1, 1, 7)
            dup_dng.write_bytes(dup_buf)
            with self.assertRaisesRegex(ValueError, 'duplicate DNG image width'):
                read_tags(dup_dng, expected_compression=7, expected_width=1920, expected_height=1536, expected_bps=16)
            # 4. DEVICE NVIDIA-compatible, stage > seq*1000, and MLVApp.exe pin mismatch rejected
            log, pins = trial_log()
            with self.assertRaisesRegex(ValueError, 'NVIDIA driver record'):
                verify_export(log.replace('DEVICE NVIDIA test ', 'DEVICE NVIDIA-compatible '), pins)
            with self.assertRaisesRegex(ValueError, 'stage timing'):
                verify_export(log.replace(' 1,2,3,4,5,6\n', ' 3000,2,3,4,5,6\n'), pins)
            with self.assertRaisesRegex(ValueError, 'MLVApp.exe'):
                verify_export(log, dict(pins, **{'MLVApp.exe': '0' * 64}))
            # 5. SOF3 precision=0 and missing DNG files on disk rejected
            p0_buf = bytearray(big_buf)
            p0_buf[200 + lj92_hdr.index(b'\xff\xc3') + 4] = 0
            p0_dng = root / 'p0_lj92.dng'
            p0_dng.write_bytes(p0_buf)
            with self.assertRaisesRegex(ValueError, 'invalid lossless JPEG DNG strip'):
                read_tags(p0_dng, expected_compression=7, expected_width=1920, expected_height=1536, expected_bps=16)
            fx_dir = root / 'fx_disk'
            fx_dir.mkdir()
            fx_binding = dict(source=SHA, exe=HEX, dll=HEX, host='bachelor')
            fx_cases = ['amaze-lossless-' + k for k in ('saved', 'off', 'sampled', 'resume', 'invalid', 'fresh')]
            fx_cases.extend(('amaze-uncompressed-saved', 'mean-lossless-saved', 'mean-uncompressed-saved'))
            fx_rows = []
            from tools.factory.gpu_export_check import short_neutral
            for case in fx_cases:
                method, codec, mode = case.split('-')
                for arm in ('cpu', 'cuda'):
                    tname = f'{case}-{arm}'
                    fx_frames = [dict(
                        frame_index=i, success=True, gpu_export_rc=0,
                        raw_output_state='compressed_raw' if codec == 'lossless' else 'uncompressed_raw',
                        gpu_export_attempted=(arm == 'cuda'), gpu_export_replaced=(arm == 'cuda'),
                        gpu_export_trusted=(arm == 'cuda')) for i in range(16)]
                    fx_stages = {k: {'avg_ms': 1} for k in ('frame_total_ms', 'llrawproc_dual_iso_ms',
                                                            'raw_read_decode_unpack_ms')}
                    fx_cnt = 16 if arm == 'cuda' else 0
                    fx_profile = dict(
                        build_id=SHA, frame_count=16, machineFingerprint={'build_sha': SHA},
                        frames=fx_frames, gpu_export_attempted_frames=fx_cnt,
                        gpu_export_replaced_frames=fx_cnt, gpu_export_trusted_frames=fx_cnt,
                        gpu_export_skipped_frames=(16 if arm == 'cpu' else 0), stages=fx_stages)
                    (fx_dir / (tname + '.json')).write_text(json.dumps(fx_profile), encoding='utf-8')
                    src_line = 'source=saved keyframes=2 dynamic=true\n' if mode in ('saved', 'resume', 'fresh') else 'source=sampled\n'
                    (fx_dir / (tname + '.log')).write_text(f'disoAveraging={int(method == "mean")}\n{src_line}DONE input exported=16 skipped=0\n', encoding='utf-8')
                    (fx_dir / (tname + '.marxml')).write_text(gate.recipe_for(mode, method == 'mean'), encoding='utf-8')
                    fx_tags = [
                        {'50730': [(10 + (2 if mode == 'saved' else 4) * i) / 100],
                         '50718': [3.0, 1.0],
                         '50728': list(short_neutral(i, mode))}
                        for i in range(16)
                    ] if mode in ('saved', 'resume', 'fresh') else []
                    mode_tag = 'resume' if mode in ('resume', 'fresh') else mode
                    if mode in ('saved', 'resume', 'fresh'):
                        row_hashes = [hashlib.sha256(f'{method}:{codec}:saved:0'.encode()).hexdigest()] + [
                            hashlib.sha256(f'{method}:{codec}:{mode_tag}:{i}'.encode()).hexdigest() for i in range(1, 16)]
                    elif mode in ('sampled', 'invalid'):
                        row_hashes = [hashlib.sha256(f'{method}:{codec}:sampled:{i}'.encode()).hexdigest() for i in range(16)]
                    else:
                        row_hashes = [hashlib.sha256(f'{method}:{codec}:off:{i}'.encode()).hexdigest() for i in range(16)]
                    fx_rows.append(dict(
                        name=tname, seconds=1.0,
                        profile=gate.digest(fx_dir / (tname + '.json')),
                        log=gate.digest(fx_dir / (tname + '.log')),
                        sidecar=gate.digest(fx_dir / (tname + '.marxml')),
                        levels=f' la={int(mode != "off")} dyn=1', tags=fx_tags, hashes=row_hashes))
            gate.publish(fx_dir / 'matrix.json', dict(
                identity=dict(source=SHA, exe=HEX, dll=HEX, clip=gate.CLIP_HASH, host='BACHELOR'),
                rows=fx_rows))
            with self.assertRaisesRegex(ValueError, 'files'):
                gate.fixture(fx_dir, fx_binding)
            def make_fx_dng(comp, kelvin_val, wb_triplet):
                fx_entries = [(256, 4, 1, 1808), (257, 4, 1, 2268), (258, 3, 1, 16), (259, 3, 1, comp),
                              (273, 4, 1, 220), (279, 4, 1, lj_cnt if comp == 7 else 1808 * 2268 * 2),
                              (50718, 5, 2, 132), (50728, 5, 3, 148), (50730, 10, 1, 172)]
                out = bytearray(220 + (lj_cnt if comp == 7 else 1808 * 2268 * 2))
                struct.pack_into('<4sIH', out, 0, b'II*\x00', 8, len(fx_entries))
                for idx_e, (tg, kd, ct, vl) in enumerate(fx_entries):
                    struct.pack_into('<HHII', out, 10 + 12 * idx_e, tg, kd, ct, vl)
                struct.pack_into('<II', out, 132, 3, 1)
                struct.pack_into('<II', out, 140, 1, 1)
                for idx_w, wv in enumerate(wb_triplet):
                    struct.pack_into('<II', out, 148 + 8 * idx_w, 1000000, round(1000000 / wv))
                struct.pack_into('<ii', out, 172, round(kelvin_val * 100), 100)
                if comp == 7:
                    out[220:220 + len(lj_hdr)] = lj_hdr
                    out[220 + lj_cnt - 2:220 + lj_cnt] = b'\xff\xd9'
                return bytes(out)
            dng_cache = {}
            for row in fx_rows:
                method_r, codec_r, mode_r, _ = row['name'].split('-')
                comp_r = 7 if codec_r == 'lossless' else 1
                mode_key = 'resume' if mode_r in ('resume', 'fresh') else mode_r
                inp = fx_dir / row['name'] / 'input'
                inp.mkdir(parents=True)
                row_hashes_real = []
                for i in range(16):
                    m_eff = 'saved' if (i == 0 and mode_key in ('saved', 'resume')) else mode_key
                    ck = (comp_r, m_eff, i)
                    if ck not in dng_cache:
                        kv = (10 + (2 if m_eff == 'saved' else 4) * i) / 100 if m_eff in ('saved', 'resume') else 0.1
                        wb = short_neutral(i, m_eff if m_eff in ('saved', 'resume') else 'saved')
                        raw_dng = make_fx_dng(comp_r, kv, wb)
                        dng_cache[ck] = (raw_dng, hashlib.sha256(raw_dng).hexdigest())
                    raw_dng, dg = dng_cache[ck]
                    (inp / f'{i:02d}.dng').write_bytes(raw_dng)
                    row_hashes_real.append(dg)
                row['hashes'] = row_hashes_real
            gate.publish(fx_dir / 'matrix.json', dict(
                identity=dict(source=SHA, exe=HEX, dll=HEX, clip=gate.CLIP_HASH, host='BACHELOR'),
                rows=fx_rows))
            gate.fixture(fx_dir, fx_binding)
            bad_p = fx_dir / fx_rows[0]['name'] / 'input' / '00.dng'
            bad_p.write_bytes(b'JUNK')
            fx_rows[0]['hashes'][0] = gate.digest(bad_p)
            gate.publish(fx_dir / 'matrix.json', dict(
                identity=dict(source=SHA, exe=HEX, dll=HEX, clip=gate.CLIP_HASH, host='BACHELOR'),
                rows=fx_rows))
            with self.assertRaisesRegex(ValueError, 'DNG byte order or header'):
                gate.fixture(fx_dir, fx_binding)

    def test_r28_sol_and_fable_gates(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # 1. INV-5: AGENT_BUSY with empty chains requires exitCode == 20.
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            for idx, bad_exit in enumerate((0, None)):
                req_dir = root / f'busy_{idx}'
                req_dir.mkdir()
                (req_dir / 'request.json').write_text(json.dumps(plan), encoding='utf-8')
                (req_dir / 'result.json').write_text(json.dumps(dict(plan, status='busy', running=False)), encoding='utf-8')
                summary = dict(schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus',
                               reason='AGENT_BUSY', measuredRows=0, chains=[])
                if bad_exit is not None:
                    summary['exitCode'] = bad_exit
                (req_dir / 'venue-baseline.json').write_text(json.dumps(summary), encoding='utf-8')
                self.assertEqual(gate.assess(plan, req_dir), ('reconcile', 'unexpected AGENT_BUSY exit code'))
            ok_dir = root / 'busy_ok'
            ok_dir.mkdir()
            (ok_dir / 'request.json').write_text(json.dumps(plan), encoding='utf-8')
            (ok_dir / 'result.json').write_text(json.dumps(dict(plan, status='busy', running=False)), encoding='utf-8')
            (ok_dir / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus',
                reason='AGENT_BUSY', measuredRows=0, chains=[], exitCode=20)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, ok_dir), ('retry', 'busy'))

            # 2. INV-4 / fable B1: clamped 8x cell rejects 1x scaleRequestStart/scaleRequestLast.
            pv_dir = root / 'pv'
            pv_dir.mkdir()
            binding = dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX)
            (pv_dir / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            (pv_dir / 'preview-8-pause.modules.json').write_text(json.dumps(dict(
                observedUtc='2026-12-17T00:00:05Z', pid=1234, binding=gate.digest(pv_dir / 'binding.json'),
                host='ultra-magnus', attempt=1, scale=8, mode='pause', exe=HEX, dll=HEX, debayer=HEX)), encoding='utf-8')
            (pv_dir / 'preview-8-pause.receipt.json').write_text(json.dumps(dict(
                process=dict(exitCode=0, timedOut=False, id=1234, startedAtUtc='2026-12-17T00:00:00Z', endedAtUtc='2026-12-17T00:00:10Z'),
                inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                visualQuality=dict(scaleRequestStart=1, scaleRequestLast=1, scaleActiveLast=1),
                validation=dict(ok=True, scale=1, presentedFrames=1, trace=['a']))), encoding='utf-8')
            row = dict(scale=8, mode='pause', actual_scale=1, reason='DECLARED_CLAMP', frames=1, cuda_frames=1,
                       display_width=1920, display_height=1080, readbacks=0, trace=['a'])
            with self.assertRaisesRegex(ValueError, 'preview receipt requested scale mismatch'):
                gate.check_modules(pv_dir, binding, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), row)

            # 3. fable H2: _pin_directory blocks concurrent rename on Windows.
            if os.name == 'nt':
                pin_target = root / 'pin' / 'sub'
                pin_target.mkdir(parents=True)
                with gate._pin_directory(pin_target, root=root / 'pin'):
                    with self.assertRaises(OSError):
                        os.rename(pin_target, root / 'pin' / 'renamed')

    def test_bench_admission_rejects_reparse_and_state_escape(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            state = root / 'state'
            folder = state / SHA / 'bachelor' / '1'
            plan = gate.plan_for(SHA, ['src/mlv/llrawproc/dualiso.c'], 'bachelor', attempt=1)
            gate.publish(folder / 'request.json', plan)
            req_hash = gate.digest(folder / 'request.json')
            card = f'GPU-BENCH-{SHA[:12].upper()}-BACHELOR-1'
            gate.check_bench_admission(folder / 'request.json', req_hash, card, state=state)
            with self.assertRaises(ValueError):
                gate.check_bench_admission(folder / 'request.json', req_hash, card, state=root / 'other-state')
            if os.name == 'nt':
                junc_state = root / 'junc-state'
                junc_parent = junc_state / SHA / 'bachelor'
                junc_parent.mkdir(parents=True)
                real_dir = root / 'real-attempt'
                gate.publish(real_dir / 'request.json', plan)
                r = subprocess.run(['cmd', '/c', 'mklink', '/J', str(junc_parent / '1'), str(real_dir)],
                                   capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stderr)
                with self.assertRaisesRegex(ValueError, 'reparse point under state'):
                    gate.check_bench_admission(junc_parent / '1' / 'request.json',
                                               gate.digest(real_dir / 'request.json'), card, state=junc_state)
                real_root = root / 'real-state-parent'
                (real_root / 'state' / SHA / 'bachelor' / '1').mkdir(parents=True)
                real_req = real_root / 'state' / SHA / 'bachelor' / '1' / 'request.json'
                gate.publish(real_req, plan)
                r2 = subprocess.run(['cmd', '/c', 'mklink', '/J', str(root / 'state-link'), str(real_root)],
                                    capture_output=True, text=True)
                self.assertEqual(r2.returncode, 0, r2.stderr)
                anc_req = root / 'state-link' / 'state' / SHA / 'bachelor' / '1' / 'request.json'
                with self.assertRaisesRegex(ValueError, 'reparse point under state'):
                    gate.check_bench_admission(anc_req, gate.digest(real_req), card, state=root / 'state-link' / 'state')

    def test_check_oracles_rejects_indented_fail(self):
        log = '\n'.join([
            ' [FAIL] DualIsoPipeline.Extra',
            '[PASS] DualIsoPipeline.' + gate.ORACLES[0],
            '[PASS] DualIsoPipeline.' + gate.ORACLES[1],
            '[SUMMARY] tests=2 assertions=1 skipped=0 failed=0',
        ])
        with self.assertRaisesRegex(ValueError, 'failed oracle'):
            gate.check_oracles(log)

    def test_work_rejects_symlink_request_leaf(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            state = root / 'state'
            folder = state / SHA / 'bachelor' / '1'
            folder.mkdir(parents=True)
            ext = root / 'external.json'
            ext.write_text(json.dumps(dict(source=SHA, host='bachelor', attempt=1, cases=['mesh'])), encoding='utf-8')
            req = folder / 'request.json'
            try:
                os.symlink(ext, req)
            except OSError:
                req.write_text(ext.read_text(encoding='utf-8'), encoding='utf-8')
                with unittest.mock.patch.object(Path, 'is_symlink', autospec=True,
                                                side_effect=lambda self: self == req):
                    self.assertEqual(gate.work(state), [])
                return
            self.assertEqual(gate.work(state), [])

    def test_fixture_and_digest_reject_symlink_leaf(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            folder = root / 'attempt'
            folder.mkdir()
            ext = root / 'ext.json'
            ext.write_text('{}', encoding='utf-8')
            mat = folder / 'matrix.json'
            try:
                os.symlink(ext, mat)
            except OSError:
                mat.write_text('{}', encoding='utf-8')
                with unittest.mock.patch.object(Path, 'is_symlink', autospec=True,
                                                side_effect=lambda self: self == mat):
                    with self.assertRaisesRegex(ValueError, 'reparse point'):
                        gate.fixture(folder, dict(source=SHA, exe=HEX, dll=HEX, host='bachelor'))
                    with self.assertRaisesRegex(ValueError, 'reparse point'):
                        gate.digest(mat)
                return
            with self.assertRaisesRegex(ValueError, 'reparse point'):
                gate.fixture(folder, dict(source=SHA, exe=HEX, dll=HEX, host='bachelor'))
            with self.assertRaisesRegex(ValueError, 'reparse point'):
                gate.digest(mat)

    def test_vectors_digest_and_ancestor_digest_reject_reparse(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            vec = root / 'vectors'
            vec.mkdir()
            ext = root / 'ext.bin'
            ext.write_bytes(b'abc')
            sym = vec / 'ext.bin'
            try:
                os.symlink(ext, sym)
            except OSError:
                sym.write_bytes(b'abc')
                with unittest.mock.patch.object(Path, 'is_symlink', autospec=True,
                                                side_effect=lambda self: self == sym):
                    with self.assertRaisesRegex(ValueError, 'reparse point'):
                        gate.vectors_digest(vec)
            else:
                with self.assertRaisesRegex(ValueError, 'reparse point'):
                    gate.vectors_digest(vec)
            if os.name == 'nt':
                real_dir = root / 'real-bin'
                real_dir.mkdir()
                (real_dir / 'MLVApp.exe').write_bytes(b'exe')
                r = subprocess.run(['cmd', '/c', 'mklink', '/J', str(root / 'bin-link'), str(real_dir)],
                                   capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stderr)
                with self.assertRaisesRegex(ValueError, 'reparse point'):
                    gate.digest(root / 'bin-link' / 'MLVApp.exe')

    def test_r39_sol_blockers_and_dispatch_state_root(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            chain = [dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]
            for idx, (reason, bad_exit, expected_msg) in enumerate((
                ('AGENT_BUSY', 22, 'unexpected AGENT_BUSY exit code'),
                ('NO_MEASUREMENT', 3, 'unexpected NO_MEASUREMENT exit code'),
            )):
                req_dir = root / f'case_{idx}'
                req_dir.mkdir()
                (req_dir / 'request.json').write_text(json.dumps(plan), encoding='utf-8')
                (req_dir / 'result.json').write_text(json.dumps(dict(plan, status='busy', running=False)), encoding='utf-8')
                (req_dir / 'venue-baseline.json').write_text(json.dumps(dict(
                    schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                    reason=reason, exitCode=bad_exit, measuredRows=0, chains=chain)), encoding='utf-8')
                self.assertEqual(gate.assess(plan, req_dir), ('reconcile', expected_msg))

            # Lossless JPEG allowlist rejects DRI (0xDD) and SOF0 (0xC0) markers before SOS
            from tools.factory import gpu_export_check as exp
            base_strip = bytes.fromhex(
                'ffd8'
                'ffc3000b0c0001000401011100'
                'ffc40014000100000000000000000000000000000000'
                'ffda0008010100010000'
                '00ffd9'
            )
            def _make_dng(name, strip):
                p = root / name
                entries = [(256, 4, 1, 2), (257, 4, 1, 2), (258, 3, 1, 16), (259, 3, 1, 7),
                           (273, 4, 1, 200), (279, 4, 1, len(strip)),
                           (50718, 5, 2, 120), (50728, 5, 3, 136), (50730, 10, 1, 160)]
                buf = bytearray(200 + len(strip))
                struct.pack_into('<4sIH', buf, 0, b'II*\x00', 8, len(entries))
                for idx, (tag, kind, cnt, val) in enumerate(entries):
                    struct.pack_into('<HHII', buf, 10 + 12 * idx, tag, kind, cnt, val)
                for off in (120, 128, 136, 144, 152, 160):
                    struct.pack_into('<ii', buf, off, 1, 2)
                buf[200:] = strip
                p.write_bytes(buf)
                return p
            exp.read_tags(_make_dng('good_control.dng', base_strip), expected_compression=7, expected_width=2, expected_height=2, expected_bps=16)
            dri_strip = base_strip[:2] + bytes.fromhex('ffdd00040001') + base_strip[2:]
            sof0_strip = base_strip[:2] + bytes.fromhex('ffc0000b080001000401011100') + base_strip[2:]
            for idx, bad_strip in enumerate((dri_strip, sof0_strip)):
                dng = _make_dng(f'bad_marker_{idx}.dng', bad_strip)
                with self.assertRaisesRegex(ValueError, 'invalid lossless JPEG DNG strip'):
                    exp.read_tags(dng, expected_compression=7, expected_width=2, expected_height=2, expected_bps=16)

            dispatch_ps1 = (ROOT / 'tools/factory/Invoke-GpuBenchDispatch.ps1').read_text(encoding='utf-8')
            self.assertIn('--admit-state $StateDir', dispatch_ps1)

            # Boolean true must not match integer scale=1 in check_modules
            pv_dir = root / 'pv_bool'
            pv_dir.mkdir()
            binding = dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX)
            (pv_dir / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            (pv_dir / 'preview-1-pause.modules.json').write_text(json.dumps(dict(
                observedUtc='2026-12-17T00:00:05Z', pid=1234, binding=gate.digest(pv_dir / 'binding.json'),
                host='ultra-magnus', attempt=1, scale=True, mode='pause', exe=HEX, dll=HEX, debayer=HEX)), encoding='utf-8')
            (pv_dir / 'preview-1-pause.receipt.json').write_text(json.dumps(dict(
                process=dict(exitCode=0, timedOut=False, id=1234, startedAtUtc='2026-12-17T00:00:00Z', endedAtUtc='2026-12-17T00:00:10Z'),
                inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                validation=dict(ok=True, scale=1, presentedFrames=1, trace=['a']))), encoding='utf-8')
            row = dict(scale=1, mode='pause', actual_scale=1, frames=1, cuda_frames=1,
                       display_width=1920, display_height=1080, readbacks=0, trace=['a'])
            with self.assertRaisesRegex(ValueError, 'preview process mismatch'):
                gate.check_modules(pv_dir, binding, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), row)

    def test_r42_sol_blockers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            chain = [dict(timedOut=True, killAttempted=True, terminationConfirmed=True)]
            for idx, (reason, code) in enumerate((('BASELINE_CAP_EXCEEDED', 24), ('CHAIN_FAILED', 27))):
                d = root / f'timeout_{idx}'
                d.mkdir()
                (d / 'request.json').write_text(json.dumps(plan), encoding='utf-8')
                (d / 'result.json').write_text(json.dumps(dict(plan, status='NO_MEASUREMENT', running=False)), encoding='utf-8')
                (d / 'venue-baseline.json').write_text(json.dumps(dict(
                    schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                    reason=reason, exitCode=code, measuredRows=0, chains=chain)), encoding='utf-8')
                self.assertEqual(gate.decision(plan, d), ('reconcile', 'unexpected baseline reason for non-measurement status'))

            pv_dir = root / 'pv_obs'
            pv_dir.mkdir()
            binding = dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX)
            (pv_dir / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            (pv_dir / 'preview-1-pause.modules.json').write_text(json.dumps(dict(
                observedUtc='2026-12-17T00:00:05Z', pid=1234, binding=gate.digest(pv_dir / 'binding.json'),
                host='ultra-magnus', attempt=1, scale=1, mode='pause', exe=HEX, dll=HEX, debayer=HEX)), encoding='utf-8')
            row = dict(scale=1, mode='pause', actual_scale=1, frames=1, cuda_frames=1,
                       display_width=1920, display_height=1080, readbacks=0, trace=['a'])
            for bad_scale in (True, 1.0):
                (pv_dir / 'preview-1-pause.receipt.json').write_text(json.dumps(dict(
                    process=dict(exitCode=0, timedOut=False, id=1234, startedAtUtc='2026-12-17T00:00:00Z', endedAtUtc='2026-12-17T00:00:10Z'),
                    inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                    validation=dict(ok=True, scale=bad_scale, presentedFrames=1))), encoding='utf-8')
                with self.assertRaisesRegex(ValueError, 'preview receipt scale mismatch'):
                    gate.check_modules(pv_dir, binding, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), row)

            import unittest.mock as _mock
            with _mock.patch.object(gate, 'publish') as mock_pub, \
                 _mock.patch.object(gate, 'build_identity', return_value=dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX, release_manifest=HEX)), \
                 _mock.patch.object(gate, 'fixture'), \
                 _mock.patch.object(gate, 'verify_export', return_value={'ok': True}):
                adm_dir = root / 'adm' / SHA / 'ultra-magnus' / '1'
                adm_dir.mkdir(parents=True)
                exp_plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['export'])
                (adm_dir / 'request.json').write_text(json.dumps(exp_plan), encoding='utf-8')
                (adm_dir / 'result.json').write_text(json.dumps(dict(
                    exp_plan, status='measured', running=False, exe=HEX, dll=HEX, buildManifestSha256=HEX)), encoding='utf-8')
                (adm_dir / 'binding.json').write_text(json.dumps(dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX, release_manifest=HEX, long=dict(a=1))), encoding='utf-8')
                (adm_dir / 'long.log').write_text('ok', encoding='utf-8')
                self.assertEqual(gate.decision(exp_plan, adm_dir, read_only=True), ('verified', 'all requested checks passed'))
                mock_pub.assert_not_called()
                self.assertEqual(gate.decision(exp_plan, adm_dir, read_only=False), ('verified', 'all requested checks passed'))
                mock_pub.assert_called_once()

            # LR-01: build_identity refuses lying build-manifest / recon-manifest fields
            id_dir = root / 'id_lies'
            id_dir.mkdir()
            bm_base = dict(head=SHA, provenanceStampSha=SHA, dirty=False, provenanceStampDirty=0,
                           provenanceStampShaMatchesHead=True, selfContained=True, describe=SHA, sha256=HEX)
            rm_base = dict(schema='mlvapp.playback-attr-3-cuda-dll-pair-manifest.v1', sourceCommit=SHA,
                           sourceArchiveSha256=HEX,
                           reconBackendScript=dict(exitCode=0, parityHarnessRequired=True, parityHarnessPassed=True),
                           files={'igpu_recon_cuda.dll': HEX, 'igpu_amaze_debayer_cuda.dll': HEX})
            for bm_patch, rm_patch in (
                ({'head': '1' * 40}, {}),
                ({'provenanceStampShaMatchesHead': False}, {}),
                ({'selfContained': False}, {}),
                ({}, {'reconBackendScript': dict(exitCode=0, parityHarnessRequired=True, parityHarnessPassed=False)}),
            ):
                bm = dict(bm_base, **bm_patch)
                rm = dict(rm_base, **rm_patch)
                (id_dir / 'build-manifest.json').write_text(json.dumps(bm), encoding='utf-8')
                (id_dir / 'recon-manifest.json').write_text(json.dumps(rm), encoding='utf-8')
                with self.assertRaises(ValueError):
                    gate.build_identity(plan, id_dir, HEX)

            # gpu_preview_frames > 0 must be rejected in CPU fallback and no-readback modes
            for mode, cuda_f, expected_err in (('cold', 0, 'preview cpu-fallback used gpu'),
                                               ('no-readback', 3, 'preview no-readback used readback')):
                gpv_dir = root / f'gpv_{mode}'
                gpv_dir.mkdir()
                (gpv_dir / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
                (gpv_dir / f'preview-1-{mode}.modules.json').write_text(json.dumps(dict(
                    observedUtc='2026-12-17T00:00:05Z', pid=1234, binding=gate.digest(gpv_dir / 'binding.json'),
                    host='ultra-magnus', attempt=1, scale=1, mode=mode, exe=HEX,
                    dll=(HEX if cuda_f else None), debayer=(HEX if cuda_f else None))), encoding='utf-8')
                (gpv_dir / f'preview-1-{mode}.receipt.json').write_text(json.dumps(dict(
                    process=dict(exitCode=0, timedOut=False, id=1234, startedAtUtc='2026-12-17T00:00:00Z', endedAtUtc='2026-12-17T00:00:10Z'),
                    inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                    gpu_summary=dict(session=1, cpu_frames=(0 if cuda_f else 3), gpu_preview_frames=1,
                                     gpu_recon_readback_frames=0, gpu_texture_readback_frames=0,
                                     gpu_texture_no_readback_frames=(3 if cuda_f else 0)),
                    log=dict(summary=dict(session=1)),
                    validation=dict(ok=True, scale=1, presentedFrames=4))), encoding='utf-8')
                gpv_row = dict(scale=1, mode=mode, actual_scale=1, frames=3, cuda_frames=cuda_f,
                               display_width=1920, display_height=1080, readbacks=0, trace=['a'])
                with self.assertRaisesRegex(ValueError, expected_err):
                    gate.check_modules(gpv_dir, binding, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), gpv_row)

    def test_r56_sol_and_grok_blockers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            binding = dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX)
            for mode in ('cold', 'warm', 'seek', 'pause', 'aba'):
                d = root / f'recon_zero_{mode}'
                d.mkdir()
                (d / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
                (d / f'preview-1-{mode}.modules.json').write_text(json.dumps(dict(
                    observedUtc='2026-12-17T00:00:05Z', pid=1234, binding=gate.digest(d / 'binding.json'),
                    host='ultra-magnus', attempt=1, scale=1, mode=mode, exe=HEX, dll=HEX, debayer=HEX)), encoding='utf-8')
                (d / f'preview-1-{mode}.receipt.json').write_text(json.dumps(dict(
                    process=dict(exitCode=0, timedOut=False, id=1234, startedAtUtc='2026-12-17T00:00:00Z', endedAtUtc='2026-12-17T00:00:10Z'),
                    inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                    gpu_summary=dict(cpu_frames=0, gpu_preview_frames=3,
                                     gpu_recon_readback_frames=0, gpu_texture_readback_frames=0,
                                     gpu_texture_no_readback_frames=0),
                    validation=dict(ok=True, scale=1, presentedFrames=3))), encoding='utf-8')
                row = dict(scale=1, mode=mode, actual_scale=1, frames=3, cuda_frames=3,
                           display_width=1920, display_height=1080, readbacks=0, trace=['a'])
                with self.assertRaisesRegex(ValueError, 'preview missing cuda reconstruction frames'):
                    gate.check_modules(d, binding, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), row)

            # Archive provenance: playback-attr-3-cuda-dll-job.ps1 passes -SourceSha $SourceCommit to build-backend-dll.ps1
            repo_root = Path(__file__).resolve().parents[2]
            job_text = (repo_root / 'tools' / 'profiling' / 'ultramagnus' / 'playback-attr-3-cuda-dll-job.ps1').read_text(encoding='utf-8')
            self.assertIn('-SourceSha $(ConvertTo-PsSingleQuoted $SourceCommit) -SourceDirty 0', job_text)
            backend_text = (repo_root / 'tools' / 'gpu' / 'backend' / 'build-backend-dll.ps1').read_text(encoding='utf-8')
            self.assertIn('[string]$SourceSha', backend_text)
            self.assertIn('[int]$SourceDirty', backend_text)

            # Grok G2: _verify_nt_handle_path uses pre-open expected path even if realpath later resolves to redirected target
            if os.name == 'nt':
                import ctypes
                import unittest.mock as _mock
                sample = root / 'sample.txt'
                sample.write_text('ok', encoding='utf-8')
                redirected = str(root / 'redirected.txt')
                from tools.factory import gpu_export_check as gec
                preopen = gec._nt_preopen_expected_path(sample)
                fd = os.open(sample, os.O_RDONLY)
                try:
                    def fake_final(handle, buf, buf_len, flags):
                        buf.value = redirected
                        return len(redirected)
                    with _mock.patch.object(os.path, 'realpath', return_value=redirected), \
                         _mock.patch.object(ctypes, 'WinDLL') as mock_dll:
                        k32 = mock_dll.return_value
                        k32.GetFinalPathNameByHandleW.side_effect = fake_final
                        with self.assertRaisesRegex(ValueError, 'reparse point race'):
                            gec._verify_nt_handle_path(fd, sample, 'test', expected=preopen)
                finally:
                    os.close(fd)

            # sol r57 Blocker 1 + luna r70/r71 A1: mismatched or missing session ID across any candidate must fail closed
            for tag, log_obj, top_gpu in (
                ('mismatch', dict(summary=dict(session=8), gpuSummary=dict(
                    session=7, cpu_frames=0, gpu_preview_frames=0,
                    gpu_recon_readback_frames=3, gpu_texture_readback_frames=0,
                    gpu_texture_no_readback_frames=0)), None),
                ('missing', dict(summary=dict(session=8), gpuSummary=dict(
                    cpu_frames=0, gpu_preview_frames=3,
                    gpu_recon_readback_frames=3, gpu_texture_readback_frames=0,
                    gpu_texture_no_readback_frames=0)), None),
                ('top_unbound', dict(summary=dict()), dict(
                    session=7, cpu_frames=0, gpu_preview_frames=3,
                    gpu_recon_readback_frames=3, gpu_texture_readback_frames=0,
                    gpu_texture_no_readback_frames=0)),
                ('no_summary', dict(gpuSummary=dict(
                    cpu_frames=0, gpu_preview_frames=0,
                    gpu_recon_readback_frames=3, gpu_texture_readback_frames=0,
                    gpu_texture_no_readback_frames=0)), None),
            ):
                sm_dir = root / f'session_{tag}'
                sm_dir.mkdir()
                (sm_dir / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
                (sm_dir / 'preview-1-warm.modules.json').write_text(json.dumps(dict(
                    observedUtc='2026-12-17T00:00:05Z', pid=1234, binding=gate.digest(sm_dir / 'binding.json'),
                    host='ultra-magnus', attempt=1, scale=1, mode='warm', exe=HEX, dll=HEX, debayer=HEX)), encoding='utf-8')
                rec = dict(
                    process=dict(exitCode=0, timedOut=False, id=1234, startedAtUtc='2026-12-17T00:00:00Z', endedAtUtc='2026-12-17T00:00:10Z'),
                    inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                    log=log_obj,
                    validation=dict(ok=True, scale=1, presentedFrames=3, trace=['a']),
                )
                if top_gpu is not None:
                    rec['gpu_summary'] = top_gpu
                (sm_dir / 'preview-1-warm.receipt.json').write_text(json.dumps(rec), encoding='utf-8')
                sm_row = dict(scale=1, mode='warm', actual_scale=1, frames=3, cuda_frames=3,
                              display_width=1920, display_height=1080, readbacks=0, trace=['a'])
                with self.assertRaisesRegex(ValueError, 'preview gpu_summary session mismatch'):
                    gate.check_modules(sm_dir, binding, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), sm_row)

            # luna r72 A1: malformed non-dict log.gpuSummary must fail closed
            bad_gs_dir = root / 'bad_gpu_summary_shape'
            bad_gs_dir.mkdir()
            (bad_gs_dir / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            (bad_gs_dir / 'preview-1-warm.modules.json').write_text(json.dumps(dict(
                observedUtc='2026-12-17T00:00:05Z', pid=1234, binding=gate.digest(bad_gs_dir / 'binding.json'),
                host='ultra-magnus', attempt=1, scale=1, mode='warm', exe=HEX, dll=HEX, debayer=HEX)), encoding='utf-8')
            (bad_gs_dir / 'preview-1-warm.receipt.json').write_text(json.dumps(dict(
                process=dict(exitCode=0, timedOut=False, id=1234, startedAtUtc='2026-12-17T00:00:00Z', endedAtUtc='2026-12-17T00:00:10Z'),
                inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                log=dict(summary=dict(session=8), gpuSummary=[]),
                gpu_summary=dict(cpu_frames=0, gpu_preview_frames=0, gpu_recon_readback_frames=3,
                                 gpu_texture_readback_frames=0, gpu_texture_no_readback_frames=0),
                validation=dict(ok=True, scale=1, presentedFrames=3))), encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'invalid preview gpuSummary shape'):
                gate.check_modules(bad_gs_dir, binding, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), sm_row)

            # sol r57 Blocker 2: build-backend-dll.ps1 refuses -SourceSha / -SourceDirty that disagree with git checkout
            self.assertIn('mismatches git HEAD', backend_text)
            self.assertIn('mismatches git dirty state', backend_text)

            # luna r80 A2: duplicate JSON keys (e.g. malformed log.gpuSummary before valid dict) must fail closed
            dup_dir = root / 'dup_gpu_summary_key'
            dup_dir.mkdir()
            (dup_dir / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            (dup_dir / 'preview-1-warm.modules.json').write_text(json.dumps(dict(
                observedUtc='2026-12-17T00:00:05Z', pid=1234, binding=gate.digest(dup_dir / 'binding.json'),
                host='ultra-magnus', attempt=1, scale=1, mode='warm', exe=HEX, dll=HEX, debayer=HEX)), encoding='utf-8')
            raw_dup = (
                '{"process":{"exitCode":0,"timedOut":false,"id":1234,"startedAtUtc":"2026-12-17T00:00:00Z","endedAtUtc":"2026-12-17T00:00:10Z"},'
                '"inputBindings":{"executable":{"sha256":"' + HEX + '","embeddedCommit":"' + SHA + '","dirty":0}},'
                '"log":{"summary":{"session":7},"gpuSummary":[],"gpuSummary":{"session":7,"cpu_frames":0,"gpu_preview_frames":0,"gpu_recon_readback_frames":3,"gpu_texture_readback_frames":0,"gpu_texture_no_readback_frames":0}},'
                '"validation":{"ok":true,"scale":1,"presentedFrames":3}}'
            )
            (dup_dir / 'preview-1-warm.receipt.json').write_text(raw_dup, encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'duplicate JSON key: gpuSummary'):
                gate.check_modules(dup_dir, binding, dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), sm_row)

            # luna r80 A1: gpu_fixture disk floor accounts for staged clip + all 18 retained export outputs
            clip_path = ROOT / 'tests/fixtures/clips/large_dual_iso.mlv'
            clip_bytes = clip_path.stat().st_size
            fake_exe_dir = root / 'fake_exe_dir'
            (fake_exe_dir / 'platforms').mkdir(parents=True)
            (fake_exe_dir / 'MLVApp.exe').write_bytes(b'exe')
            (fake_exe_dir / 'platforms/qwindows.dll').write_bytes(b'dll')
            with mock.patch.object(gpu_fixture.shutil, 'disk_usage', return_value=mock.Mock(free=20 * 1024**3 + clip_bytes + 16 * 1024**2)), \
                 mock.patch.object(sys, 'argv', ['gpu_fixture.py', '--exe', str(fake_exe_dir / 'MLVApp.exe'), '--source', SHA, '--out', str(root / 'fx_out'), '--clip', str(clip_path)]):
                with self.assertRaisesRegex(ValueError, 'projected disk floor'):
                    gpu_fixture.main()

            # sol r68 Blocker 2: negative measuredRows must refuse as invalid baseline (never authorize retry)
            neg_dir = root / 'neg_measured_rows'
            neg_dir.mkdir()
            (neg_dir / 'result.json').write_text(json.dumps(dict(
                source=SHA, host='ultra-magnus', attempt=1, cases=['preview'],
                status='measured', running=False, startedAtUtc='2026-12-17T00:00:00Z')), encoding='utf-8')
            (neg_dir / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT',
                measuredRows=-1, chains=[dict(terminationConfirmed=True)])), encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'invalid baseline'):
                gate.assess(dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), neg_dir)

    @unittest.skipUnless(shutil.which('pwsh') and os.name == 'nt', 'needs PowerShell 7 and a native git.cmd stand-in')
    def test_r2_adversary_040adb0f_receipt_gates(self):
        """PR 1098 r2, adversary pass on 040adb0f (RED on 040adb0f, GREEN on the fix):
        A4 a result.json or venue-baseline.json that is a DIRECTORY is malformed state, never 'pending';
        A5 the runbook's NO_MEASUREMENT result with no startedAtUtc against the writer's full baseline retries when both
        sides carry the staged build hash (PR 1098 r3: the r2 relaxation that let a result with NO buildManifestSha256 retry
        is superseded by the head's later luna r96/r97 and sol r70 contract, which requires the result hash; that shape
        now reconciles as build identity incomplete, pinned below);
        A6 a baseline startedUtc that does not parse never authorizes a retry (a normal-exit chain with null confirmation
        and no exit field stays a normal exit: the contract test_unresolved_venue_chain_preempts_retries_and_completed_rows pins)."""
        plan = dict(source=SHA, host='bachelor', attempt=1, cases=['preview'])
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for case, leaf in (('dir-result', 'result.json'), ('dir-baseline', 'venue-baseline.json')):
                with self.subTest(a4=case):
                    folder = root / case
                    folder.mkdir()
                    (folder / leaf).mkdir()
                    self.assertEqual(gate.assess(plan, folder, read_only=True), ('reconcile', 'receipt path is not a file: ' + leaf))
            folder = root / 'nomeas'
            folder.mkdir()
            gate.publish(folder / 'venue-stage-manifest.json', dict(sourceCommit=SHA))
            staged = gate.digest(folder / 'venue-stage-manifest.json').lower()
            gate.publish(folder / 'result.json', dict(plan, status='NO_MEASUREMENT', running=False))

            def baseline(**over):
                b = dict(schema='mlv-app/venue-baseline-result/v1', venue='bachelor', sourceCommit=SHA, runDir=str(folder),
                         startedUtc='2026-12-19T21:00:00.0000000Z', buildManifestSha256=staged, measuredRows=0, exitCode=0,
                         reason='NO_MEASUREMENT',
                         chains=[dict(backend='cpu', exit=0, timedOut=False, killAttempted=False, terminationConfirmed=None)])
                b.update(over)
                gate.publish(folder / 'venue-baseline.json', b)
                return gate.assess(plan, folder, read_only=True)

            # r3: a result with no build hash is incomplete under the head's contract (supersedes the r2 A5 retry).
            self.assertEqual(baseline(), ('reconcile', 'venue baseline build identity incomplete'),
                             'A5 superseded: a NO_MEASUREMENT result with no build hash')
            gate.publish(folder / 'result.json', dict(plan, status='NO_MEASUREMENT', running=False, buildManifestSha256=staged))
            self.assertEqual(baseline(), ('retry', 'NO_MEASUREMENT'), 'A5: the receipt pair with the staged hash retries')
            for label, over, want in (
                    ('A6 unparsable startedUtc', dict(startedUtc='unavailable'),
                     ('reconcile', 'invalid venue baseline timestamp')),
                    ('A6 adversary input', dict(startedUtc='unavailable',
                                                chains=[dict(timedOut=False, killAttempted=False)]),
                     ('reconcile', 'invalid venue baseline timestamp'))):
                with self.subTest(case=label):
                    self.assertEqual(baseline(**over), want)
            # A result hash with no baseline hash is still incomplete (the writer always emits the baseline hash).
            self.assertEqual(baseline(buildManifestSha256=None), ('reconcile', 'venue baseline build identity incomplete'))

    def test_runbook_terminal_receipt_names_every_field_the_gate_requires(self):
        """adversary 0f93efd6 A4 (RED on 0f93efd6): the worker's Terminal receipts contract in gpu-evidence.md names the two
        result.json fields assess() requires, buildManifestSha256 (every status) and startedAtUtc (a measured or partial
        result beside a baseline startedUtc), so a worker that follows the runbook is never reconciled for omitting them."""
        doc = (ROOT / 'tools' / 'factory' / 'gpu-evidence.md').read_text(encoding='utf-8').replace('\r\n', '\n')
        section = doc[doc.index('## Terminal receipts'):]
        self.assertIn('buildManifestSha256', section)
        self.assertIn('startedAtUtc', section)
        src = (ROOT / 'tools' / 'factory' / 'gpu_evidence.py').read_text(encoding='utf-8')
        self.assertIn("result.get('buildManifestSha256')", src)
        self.assertIn("result.get('startedAtUtc')", src)

    @unittest.skipUnless(shutil.which('pwsh') and os.name == 'nt', 'needs PowerShell 7 and a native git.cmd stand-in')
    def test_grok_g4_failed_git_status_stamps_dirty_unknown(self):
        """Grok G4 (PR 1098): build-backend-dll.ps1 reads a failed `git status --porcelain -z` as dirty-unknown:
        it stamps dirty=1 and refuses a -SourceDirty 0 claim, exactly like a dirty tree; never clean."""
        text = (ROOT / 'tools' / 'gpu' / 'backend' / 'build-backend-dll.ps1').read_text(encoding='utf-8')
        block = text[text.index('$stampRepo = '):text.index('$hitId = ')]
        # adversary A6 (r1): the reset of an inherited native-error preference sits just above the stamp block.
        reset = '$PSNativeCommandUseErrorActionPreference = $false\n'
        if reset in text:
            block = reset + block
        from tools.repo_hygiene.test_qt_profile_platform import write_fake_native_git
        with tempfile.TemporaryDirectory() as tmp:
            write_fake_native_git(Path(tmp), 'b' * 40)
            script = Path(tmp) / 'stamp_probe.ps1'
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                "$PSNativeCommandUseErrorActionPreference = $true\n"
                "$env:PATH = $env:FAKE_GIT_DIR + ';' + $env:PATH\n"
                "function Invoke-Stamp { param([string]$SourceSha = '', [int]$SourceDirty = 0)\n"
                "    $gpuRoot = 'C:\\nowhere\\tools\\gpu'\n" + block +
                "\n    'stamp=' + $stampHead + '|' + $stampDirty\n}\n"
                "if ($env:CLAIM_CLEAN -eq '1') { Invoke-Stamp -SourceDirty 0 } else { Invoke-Stamp }\n",
                encoding='utf-8')
            for rc, out, claim, want in (('128', '', '0', 'stamp=' + 'b' * 40 + '|1'),
                                         ('128', '', '1', 'mismatches git dirty state'),
                                         ('0', '', '0', 'stamp=' + 'b' * 40 + '|0'),
                                         ('0', '', '1', 'stamp=' + 'b' * 40 + '|0'),
                                         ('0', ' M x.cu', '0', 'stamp=' + 'b' * 40 + '|1'),
                                         ('0', ' M x.cu', '1', 'mismatches git dirty state')):
                with self.subTest(status_rc=rc, out=out, claim_clean=claim):
                    proc = subprocess.run(['pwsh', '-NoProfile', '-NonInteractive', '-File', str(script)],
                                          capture_output=True, text=True, timeout=60,
                                          env=dict(os.environ, STATUS_RC=rc, STATUS_OUT=out, CLAIM_CLEAN=claim,
                                                   FAKE_GIT_DIR=tmp))
                    self.assertIn(want, proc.stdout + proc.stderr)
                    self.assertEqual(proc.returncode == 0, want.startswith('stamp='), proc.stdout + proc.stderr)
            # PR 1098 r2 (adversary 040adb0f A1, RED on 040adb0f): the DLL-pair job's PATH has NO git; the supplied
            # -SourceSha/-SourceDirty stamp the archive build instead of a CommandNotFound throw.
            nogit = Path(tmp) / 'nogit_probe.ps1'
            nogit.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                "$PSNativeCommandUseErrorActionPreference = $true\n"
                "$env:PATH = Join-Path $env:SystemRoot 'System32'\n"
                "function Invoke-Stamp { param([string]$SourceSha = '', [int]$SourceDirty = 0)\n"
                "    $gpuRoot = 'C:\\nowhere\\tools\\gpu'\n" + block +
                "\n    'stamp=' + $stampHead + '|' + $stampDirty\n}\n"
                "Invoke-Stamp -SourceSha ('c' * 40) -SourceDirty 0\n", encoding='utf-8')
            pwsh = shutil.which('pwsh')
            proc = subprocess.run([pwsh, '-NoProfile', '-NonInteractive', '-File', str(nogit)],
                                  capture_output=True, text=True, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn('stamp=' + 'c' * 40 + '|0', proc.stdout)

    def test_r70_sol_no_measurement_omits_and_chains(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview'])
            chain = [dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]
            for status in ('busy', 'measured'):
                req_dir = root / f'omit_exit_{status}'
                req_dir.mkdir()
                (req_dir / 'result.json').write_text(json.dumps(dict(
                    plan, status=status, running=False, startedAtUtc='2026-12-17T00:00:00Z')), encoding='utf-8')
                (req_dir / 'venue-baseline.json').write_text(json.dumps(dict(
                    schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                    startedUtc='2026-12-17T00:00:01Z', reason='NO_MEASUREMENT',
                    measuredRows=0, chains=chain)), encoding='utf-8')
                self.assertEqual(gate.assess(plan, req_dir), ('reconcile', 'unexpected NO_MEASUREMENT exit code'))

                omit_rows = root / f'omit_rows_{status}'
                omit_rows.mkdir()
                (omit_rows / 'result.json').write_text(json.dumps(dict(
                    plan, status=status, running=False, startedAtUtc='2026-12-17T00:00:00Z')), encoding='utf-8')
                (omit_rows / 'venue-baseline.json').write_text(json.dumps(dict(
                    schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                    startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT',
                    chains=chain)), encoding='utf-8')
                with self.assertRaisesRegex(ValueError, 'invalid baseline'):
                    gate.assess(plan, omit_rows)

            for status in ('measured', 'partial'):
                empty_chains = root / f'empty_chains_{status}'
                empty_chains.mkdir()
                (empty_chains / 'result.json').write_text(json.dumps(dict(
                    plan, status=status, running=False, startedAtUtc='2026-12-17T00:00:00Z')), encoding='utf-8')
                (empty_chains / 'venue-baseline.json').write_text(json.dumps(dict(
                    schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                    startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT',
                    measuredRows=0, chains=[])), encoding='utf-8')
                self.assertEqual(gate.assess(plan, empty_chains), ('reconcile', 'missing venue process history'))

                for side in ('result_only', 'baseline_only'):
                    one_side = root / f'one_side_build_{status}_{side}'
                    one_side.mkdir()
                    res_payload = dict(plan, status=status, running=False, startedAtUtc='2026-12-17T00:00:00Z')
                    base_payload = dict(schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus',
                                        sourceCommit=SHA, startedUtc='2026-12-17T00:00:01Z', exitCode=0,
                                        reason='NO_MEASUREMENT', measuredRows=0, chains=chain)
                    if side == 'result_only':
                        res_payload['buildManifestSha256'] = 'a' * 64
                    else:
                        base_payload['buildManifestSha256'] = 'a' * 64
                    (one_side / 'result.json').write_text(json.dumps(res_payload), encoding='utf-8')
                    (one_side / 'venue-baseline.json').write_text(json.dumps(base_payload), encoding='utf-8')
                    self.assertEqual(gate.assess(plan, one_side), ('reconcile', 'venue baseline build identity incomplete'))

    def test_r92_luna_a1_oversized_png_refused_without_oom(self):
        import struct
        import zlib
        def _chunk(ctype, payload):
            return struct.pack('>I', len(payload)) + ctype + payload + struct.pack('>I', zlib.crc32(ctype + payload) & 0xFFFFFFFF)
        ihdr = struct.pack('>IIBBBBB', 2147483647, 2, 8, 0, 0, 0, 0)
        idat = zlib.compress(b'\x00' * 1024)
        huge_png = b'\x89PNG\r\n\x1a\n' + _chunk(b'IHDR', ihdr) + _chunk(b'IDAT', idat) + _chunk(b'IEND', b'')
        with self.assertRaisesRegex(ValueError, 'preview screenshot file mismatch'):
            gate._check_png(huge_png, 2147483647, 2)

    @unittest.skipUnless(os.name == 'nt', 'Windows FILE_SHARE_READ handle lock')
    def test_r93_luna_a1_pin_readonly_files_blocks_swap(self):
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp) / 'pkg'
            pkg.mkdir()
            p = pkg / 'harness.exe'
            p.write_bytes(b'original')
            if os.name == 'nt':
                with gate._pin_readonly_files([p]):
                    with self.assertRaises(PermissionError):
                        p.write_bytes(b'swapped')
                    with self.assertRaises(PermissionError):
                        p.unlink()
                    with self.assertRaises(PermissionError):
                        pkg.rename(Path(tmp) / 'pkg_swapped')
            else:
                with self.assertRaisesRegex(ValueError, 'mesh executable mismatch'):
                    with gate._pin_readonly_files([p]):
                        p.unlink()
                        p.write_bytes(b'swapped')

    def test_r72_sol_malformed_build_manifest_sha_reconciles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview'])
            chain = [dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]
            for idx, bad_sha in enumerate(('pending', '', False, 0, None, [], {}, 1)):
                for status in ('NO_MEASUREMENT', 'busy', 'measured', 'partial'):
                    req_dir = root / f'malformed_{idx}_{status}'
                    req_dir.mkdir()
                    (req_dir / 'result.json').write_text(json.dumps(dict(
                        plan, status=status, running=False, startedAtUtc='2026-12-17T00:00:00Z',
                        buildManifestSha256=bad_sha)), encoding='utf-8')
                    (req_dir / 'venue-baseline.json').write_text(json.dumps(dict(
                        schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                        startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT',
                        measuredRows=0, chains=chain, buildManifestSha256=bad_sha)), encoding='utf-8')
                    self.assertEqual(gate.assess(plan, req_dir), ('reconcile', 'venue baseline build identity incomplete'))
            no_base = root / 'no_baseline_pending'
            no_base.mkdir()
            (no_base / 'result.json').write_text(json.dumps(dict(
                plan, status='NO_MEASUREMENT', running=False, startedAtUtc='2026-12-17T00:00:00Z',
                buildManifestSha256='pending')), encoding='utf-8')
            self.assertEqual(gate.assess(plan, no_base), ('reconcile', 'venue baseline build identity incomplete'))

    def test_r96_luna_a1_no_measurement_missing_build_manifest_sha_reconciles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview'])
            no_base = root / 'no_baseline_missing_sha'
            no_base.mkdir()
            (no_base / 'result.json').write_text(json.dumps(dict(
                plan, status='NO_MEASUREMENT', running=False, startedAtUtc='2026-12-17T00:00:00Z')), encoding='utf-8')
            self.assertEqual(gate.assess(plan, no_base), ('reconcile', 'venue baseline build identity incomplete'))

            both_missing = root / 'both_missing_sha'
            both_missing.mkdir()
            chain = [dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]
            (both_missing / 'result.json').write_text(json.dumps(dict(
                plan, status='NO_MEASUREMENT', running=False, startedAtUtc='2026-12-17T00:00:00Z')), encoding='utf-8')
            (both_missing / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT',
                measuredRows=0, chains=chain)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, both_missing), ('reconcile', 'venue baseline build identity incomplete'))

    def test_r97_luna_a1_a2_oversized_ancillary_and_partial_no_measurement_missing_sha(self):
        import struct
        import zlib
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview'])
            chain = [dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]
            for status in ('partial', 'measured', 'busy'):
                d = root / f'missing_sha_{status}'
                d.mkdir()
                (d / 'result.json').write_text(json.dumps(dict(
                    plan, status=status, running=False, startedAtUtc='2026-12-17T00:00:00Z')), encoding='utf-8')
                (d / 'venue-baseline.json').write_text(json.dumps(dict(
                    schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                    startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT',
                    measuredRows=0, chains=chain)), encoding='utf-8')
                self.assertEqual(gate.assess(plan, d), ('reconcile', 'venue baseline build identity incomplete'))

            def chunk(ctype, data):
                return struct.pack('>I', len(data)) + ctype + data + struct.pack('>I', zlib.crc32(ctype + data) & 0xFFFFFFFF)

            ihdr = struct.pack('>IIBBBBB', 1, 1, 8, 2, 0, 0, 0)
            idat = zlib.compress(b'\x00\x00\x00\x00')
            big_anc = chunk(b'tEXt', b'a' * (16 * 1024 * 1024 + 1))
            png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + big_anc + chunk(b'IDAT', idat) + chunk(b'IEND', b'')
            with self.assertRaises(ValueError):
                gate._check_png(png, 1, 1)

            half_plus = chunk(b'tEXt', b'a' * (8 * 1024 * 1024 + 1))
            png_split = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + half_plus + half_plus + chunk(b'IDAT', idat) + chunk(b'IEND', b'')
            with self.assertRaises(ValueError):
                gate._check_png(png_split, 1, 1)

    def test_r99_luna_a1_factory_gpu_routing_triggers_all_cases(self):
        for path in ('tools/factory/Invoke-GpuBenchDispatch.ps1', 'tools/factory/Invoke-GpuEvidence.ps1'):
            self.assertEqual(gate.affected([path]), ['export', 'mesh', 'preview'], path)

    def test_r100_luna_a1_measured_missing_build_manifest_sha_reconciles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            adm_dir = root / 'adm' / SHA / 'ultra-magnus' / '1'
            adm_dir.mkdir(parents=True)
            exp_plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['export'])
            chain = [dict(timedOut=False, killAttempted=False, terminationConfirmed=None)]
            (adm_dir / 'request.json').write_text(json.dumps(exp_plan), encoding='utf-8')
            (adm_dir / 'result.json').write_text(json.dumps(dict(
                exp_plan, status='measured', running=False, exe=HEX, dll=HEX)), encoding='utf-8')
            (adm_dir / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                exitCode=0, reason='OK', measuredRows=1, chains=chain)), encoding='utf-8')
            (adm_dir / 'binding.json').write_text(json.dumps(dict(
                source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX, long=dict(a=1))), encoding='utf-8')
            (adm_dir / 'long.log').write_text('ok', encoding='utf-8')
            with mock.patch.object(gate, 'build_identity', return_value=dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX)), \
                 mock.patch.object(gate, 'fixture'), \
                 mock.patch.object(gate, 'verify_export', return_value={'ok': True}):
                self.assertEqual(gate.decision(exp_plan, adm_dir, read_only=True),
                                 ('reconcile', 'venue baseline build identity incomplete'))

    def test_r101_luna_a1_capture_mesh_pins_vector_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            vdir = root / 'vectors'
            vdir.mkdir()
            vec_file = vdir / 'v1.bin'
            vec_file.write_bytes(b'vector-bytes')
            if os.name == 'nt':
                with gate._pin_readonly_files([vec_file]):
                    with self.assertRaises(PermissionError):
                        vec_file.write_bytes(b'tampered')
                    with self.assertRaises(PermissionError):
                        vdir.rename(root / 'vectors_swapped')
            else:
                with self.assertRaisesRegex(ValueError, 'mesh executable mismatch'):
                    with gate._pin_readonly_files([vec_file]):
                        vec_file.unlink()
                        vec_file.write_bytes(b'tampered')

    def test_r102_luna_a1_cli_rejects_partial_scan_bounds(self):
        with tempfile.TemporaryDirectory() as tmp:
            for extra in (['--base', '0' * 40], ['--head', '1' * 40], ['--base', '', '--head', '1' * 40]):
                res = subprocess.run(
                    [sys.executable, '-B', str(ROOT / 'tools/factory/gpu_evidence.py'), '--state', tmp, *extra],
                    capture_output=True, text=True)
                self.assertEqual(res.returncode, 2, (extra, res.stderr))
                self.assertIn('--base and --head must be supplied together', res.stderr)

    def test_r104_luna_a1_read_no_reparse_enforces_max_bytes(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'sample.bin'
            p.write_bytes(b'0123456789')
            self.assertEqual(gate._read_safe_bytes(Path(tmp), p, max_bytes=10), b'0123456789')
            with self.assertRaises(ValueError):
                gate._read_safe_bytes(Path(tmp), p, max_bytes=9)

    def test_r109_luna_a1_posix_pin_readonly_files_clean_exit(self):
        snap = os.stat_result((0o100644, 42, 7, 1, 0, 0, 12, 100, 200, 300))
        opened = []
        closed = []
        def rec_open(*a, **kw):
            fd = 77 + len(opened)
            opened.append(fd)
            return fd
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'harness'
            with mock.patch.object(gate.os, 'name', 'posix'), \
                 mock.patch.object(gate.os, 'open', side_effect=rec_open), \
                 mock.patch.object(gate.os, 'fstat', return_value=snap), \
                 mock.patch.object(gate.os, 'lstat', return_value=snap), \
                 mock.patch.object(gate.os, 'close', side_effect=closed.append):
                with gate._pin_readonly_files([p]) as fds:
                    self.assertEqual(len(opened), len(p.parent.parts) + 1)
                    self.assertEqual(fds, {p: opened[-1]})
        self.assertEqual(closed, list(reversed(opened)))

    def test_r110_luna_a1_capture_mesh_refuses_missing_proc_fd_on_posix(self):
        snap = os.stat_result((0o100644, 42, 7, 1, 0, 0, 12, 100, 200, 300))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dll = root / 'igpu_recon_cuda.dll'
            harness = root / 'MLVApp.exe'
            oracle = root / 'pipeline_tests.exe'
            stamp = b'MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0'
            for path in (dll, harness, oracle):
                path.write_bytes(stamp)
            vdir = root / 'vectors'
            vdir.mkdir()
            (vdir / 'v1.bin').write_bytes(b'vector-bytes')
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            (root / 'plan.json').write_text(json.dumps(plan), encoding='utf-8')
            (root / 'request.json').write_text(json.dumps(plan), encoding='utf-8')
            binding = {
                'source': SHA,
                'host': 'ultra-magnus',
                'exe': gate.digest(harness),
                'dll': gate.digest(dll),
                'debayer': HEX,
                'harness': gate.digest(harness),
                'oracle': gate.digest(oracle),
                'vectors': gate.vectors_digest(vdir),
                'archive': HEX,
            }
            (root / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            identity = {
                'source': SHA,
                'host': 'ultra-magnus',
                'exe': binding['harness'],
                'dll': binding['dll'],
                'debayer': HEX,
                'archive': HEX,
            }
            fake_path = type('FakePath', (), {
                'exists': staticmethod(lambda p: False if str(p).startswith('/proc/self/fd/') else os.path.exists(p)),
                '__getattr__': lambda self, item: getattr(os.path, item),
            })()
            next_fd_110 = {'n': 70}
            fd_paths_110 = {}
            def fake_open_110(path, flags, *a, **kw):
                next_fd_110['n'] += 1
                fd = next_fd_110['n']
                dfd = kw.get('dir_fd')
                fd_paths_110[fd] = (fd_paths_110[dfd] / path) if dfd is not None else Path(path)
                return fd
            def fake_fdopen_110(fd, mode='wb', closefd=True):
                if 'r' in mode and fd in fd_paths_110 and fd_paths_110[fd].is_file():
                    return fd_paths_110[fd].open(mode)
                return open(root / f'.mock_fd_{fd}', mode)
            fake_os = type('FakeOs', (), {
                'name': 'posix',
                'open': staticmethod(fake_open_110),
                'fdopen': staticmethod(fake_fdopen_110),
                'fstat': staticmethod(lambda *a, **kw: snap),
                'lstat': staticmethod(lambda *a, **kw: snap),
                'close': staticmethod(lambda *a, **kw: None),
                'path': fake_path,
                '__getattr__': lambda self, item: getattr(os, item),
            })()
            import tools.factory.gpu_export_check as export_check
            with mock.patch.object(gate, 'os', fake_os), \
                 mock.patch.object(export_check, 'os', fake_os), \
                 mock.patch.object(gate, 'build_identity', return_value=identity), \
                 mock.patch.object(gate.platform, 'node', return_value='ultra-magnus'), \
                 mock.patch.object(gate.subprocess, 'run') as mock_run:
                with self.assertRaisesRegex(ValueError, 'pinned executable fd unavailable'):
                    gate.capture_mesh(root, dll, harness, oracle, vdir)
                mock_run.assert_not_called()

    def test_r111_luna_a1_posix_pin_directory_and_capture_mesh_pins_vectors_fd(self):
        snap_orig = os.stat_result((0o040755, 100, 7, 2, 0, 0, 0, 100, 200, 300))
        snap_swap = os.stat_result((0o040755, 999, 7, 2, 0, 0, 0, 100, 200, 300))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            vdir = root / 'vectors'
            vdir.mkdir()
            (vdir / 'v1.bin').write_bytes(b'vector-bytes')
            dll = root / 'igpu_recon_cuda.dll'
            harness = root / 'MLVApp.exe'
            oracle = root / 'pipeline_tests.exe'
            stamp = b'MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0'
            for path in (dll, harness, oracle):
                path.write_bytes(stamp)
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            (root / 'plan.json').write_text(json.dumps(plan), encoding='utf-8')
            (root / 'request.json').write_text(json.dumps(plan), encoding='utf-8')
            binding = {
                'source': SHA,
                'host': 'ultra-magnus',
                'exe': gate.digest(harness),
                'dll': gate.digest(dll),
                'debayer': HEX,
                'harness': gate.digest(harness),
                'oracle': gate.digest(oracle),
                'vectors': gate.vectors_digest(vdir),
                'archive': HEX,
            }
            (root / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            identity = {
                'source': SHA,
                'host': 'ultra-magnus',
                'exe': binding['harness'],
                'dll': binding['dll'],
                'debayer': HEX,
                'archive': HEX,
            }
            next_fd = {'n': 100}
            fd_paths = {}
            fd_pos = {}
            closed = []
            def fake_open(path, flags, *a, **kw):
                next_fd['n'] += 1
                fd = next_fd['n']
                dfd = kw.get('dir_fd')
                fd_paths[fd] = (fd_paths[dfd] / path) if dfd is not None else Path(path)
                fd_pos[fd] = 0
                return fd
            def fake_lseek(fd, pos, how):
                fd_pos[fd] = pos
                return pos
            def fake_read(fd, n):
                p = fd_paths[fd]
                data = p.read_bytes() if p.is_file() else b''
                off = fd_pos[fd]
                chunk = data[off:off + n]
                fd_pos[fd] = off + len(chunk)
                return chunk
            fake_path = type('FakePath', (), {
                'exists': staticmethod(lambda p: True if str(p).startswith('/proc/self/fd/') else os.path.exists(p)),
                '__getattr__': lambda self, item: getattr(os.path, item),
            })()
            def fake_fdopen_111(fd, mode='wb', closefd=True):
                if 'r' in mode and fd in fd_paths and fd_paths[fd].is_file():
                    return fd_paths[fd].open(mode)
                return open(root / f'.mock_fd_{fd}', mode)
            fake_os = type('FakeOs', (), {
                'name': 'posix',
                'open': staticmethod(fake_open),
                'lseek': staticmethod(fake_lseek),
                'read': staticmethod(fake_read),
                'fdopen': staticmethod(fake_fdopen_111),
                'unlink': staticmethod(lambda *a, **kw: None),
                'replace': staticmethod(lambda *a, **kw: None),
                'fstat': staticmethod(lambda fd: os.lstat(fd_paths[fd]) if (fd in fd_paths and fd_paths[fd].is_file()) else snap_orig),
                'lstat': staticmethod(lambda p: os.lstat(p) if Path(p).is_file() else snap_orig),
                'close': staticmethod(closed.append),
                'path': fake_path,
                '__getattr__': lambda self, item: getattr(os, item),
            })()
            seen_commands = []
            seen_pass_fds = []
            def fake_run(cmd, **kw):
                seen_commands.append(cmd)
                seen_pass_fds.append(kw.get('pass_fds'))
                return subprocess.CompletedProcess(cmd, 0, stdout=b'ok\n')
            import tools.factory.gpu_export_check as export_check
            with mock.patch.object(gate, 'os', fake_os), \
                 mock.patch.object(export_check, 'os', fake_os), \
                 mock.patch.object(gate, 'build_identity', return_value=identity), \
                 mock.patch.object(gate.platform, 'node', return_value='ultra-magnus'), \
                 mock.patch.object(gate.subprocess, 'run', side_effect=fake_run):
                gate.capture_mesh(root, dll, harness, oracle, vdir)
            self.assertEqual(len(seen_commands), 2)
            self.assertTrue(str(seen_commands[0][2]).replace('\\', '/').startswith('/proc/self/fd/'))
            self.assertTrue(str(seen_commands[0][3]).replace('\\', '/').startswith('/proc/self/fd/'))
            self.assertEqual(len(seen_pass_fds[0]), 4)
            self.assertTrue(len(closed) > 0)

            swap_opened = []
            swap_closed = []
            def swap_open(*a, **kw):
                fd = 88 + len(swap_opened)
                swap_opened.append(fd)
                return fd
            fake_os_swap = type('FakeOsSwap', (), {
                'name': 'posix',
                'open': staticmethod(swap_open),
                'fstat': staticmethod(lambda fd: snap_orig),
                'lstat': staticmethod(lambda p: snap_swap),
                'close': staticmethod(swap_closed.append),
                'path': fake_path,
                '__getattr__': lambda self, item: getattr(os, item),
            })()
            with mock.patch.object(gate, 'os', fake_os_swap), \
                 mock.patch.object(export_check, 'os', fake_os_swap):
                with self.assertRaisesRegex(ValueError, 'pinned directory changed'):
                    with gate._pin_directory(vdir):
                        pass
            self.assertEqual(swap_closed, list(reversed(swap_opened)))

    def test_r113_luna_a1_posix_immutable_pin_directory_catches_entry_rename_restore(self):
        snap_orig = os.stat_result((0o040755, 100, 7, 2, 0, 0, 0, 100, 200, 300), {'st_mtime_ns': 200, 'st_ctime_ns': 300})
        snap_ctime_bumped = os.stat_result((0o040755, 100, 7, 2, 0, 0, 0, 100, 200, 301), {'st_mtime_ns': 200, 'st_ctime_ns': 301})
        opened = []
        closed = []
        with tempfile.TemporaryDirectory() as tmp:
            vdir = Path(tmp) / 'vectors'
            vdir.mkdir()
            calls = {'n': 0}
            entry_count = len(vdir.parts)
            def imm_open(*a, **kw):
                fd = 91 + len(opened)
                opened.append(fd)
                return fd
            def fstat_seq(fd):
                calls['n'] += 1
                return snap_orig if calls['n'] <= entry_count else snap_ctime_bumped
            fake_os = type('FakeOsImmutable', (), {
                'name': 'posix',
                'open': staticmethod(imm_open),
                'fstat': staticmethod(fstat_seq),
                'lstat': staticmethod(lambda p: snap_ctime_bumped),
                'close': staticmethod(closed.append),
                '__getattr__': lambda self, item: getattr(os, item),
            })()
            import tools.factory.gpu_export_check as export_check
            with mock.patch.object(gate, 'os', fake_os), \
                 mock.patch.object(export_check, 'os', fake_os):
                with self.assertRaisesRegex(ValueError, 'pinned directory changed'):
                    with gate._pin_directory(vdir, immutable=True):
                        pass
            self.assertEqual(closed, list(reversed(opened)))

    def test_r144_luna_a1_posix_pin_directory_blocks_ancestor_swap(self):
        """adversary 7ab2f5fd + 1840b4fd A1: every component from root anchor down through ancestors, root, and child opens strictly via dir_fd + O_NOFOLLOW."""
        import tools.factory.gpu_export_check as export_check
        snap_orig = os.stat_result((0o040755, 100, 7, 2, 0, 0, 0, 100, 200, 300))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'safe' / 'root'
            child = root / 'run'
            child.mkdir(parents=True)
            opens = []
            closed = []
            def rec_open(path, flags, *a, **kw):
                fd = 200 + len(opens)
                opens.append((str(path), flags, kw.get('dir_fd'), fd))
                return fd
            fake_os = type('FakeOsChain', (), {
                'name': 'posix',
                'open': staticmethod(rec_open),
                'fstat': staticmethod(lambda fd: snap_orig),
                'lstat': staticmethod(lambda p: snap_orig),
                'close': staticmethod(closed.append),
                '__getattr__': lambda self, item: getattr(os, item),
            })()
            with mock.patch.object(gate, 'os', fake_os), \
                 mock.patch.object(export_check, 'os', fake_os):
                with gate._pin_directory(child, root=root) as fds:
                    self.assertEqual(len(opens), len(child.parts))
                    self.assertIsNone(opens[0][2])
                    for idx in range(1, len(opens)):
                        self.assertEqual(opens[idx][0], child.parts[idx])
                        self.assertEqual(opens[idx][2], opens[idx - 1][3])
                    self.assertEqual(fds[child], opens[-1][3])
            self.assertEqual(closed, [o[3] for o in reversed(opens)])

    def test_r145_luna_a1_read_no_reparse_pins_ancestors_and_catches_swap(self):
        """adversary 1840b4fd A1 sibling: read_no_reparse on POSIX traverses ancestors via dir_fd and rejects swapped ancestor snapshots."""
        import io
        import tools.factory.gpu_export_check as export_check
        snap_dir = os.stat_result((0o040755, 100, 7, 2, 0, 0, 0, 100, 200, 300))
        snap_dir_swap = os.stat_result((0o040755, 999, 7, 2, 0, 0, 0, 100, 200, 300))
        snap_file = os.stat_result((0o100644, 42, 7, 1, 0, 0, 5, 100, 200, 300))
        with tempfile.TemporaryDirectory() as tmp:
            safe = Path(tmp) / 'safe'
            safe.mkdir()
            target = safe / 'data.bin'
            target.write_bytes(b'hello')
            opens = []
            closed = []
            def rec_open(path, flags, *a, **kw):
                fd = 400 + len(opens)
                opens.append((str(path), kw.get('dir_fd'), fd))
                return fd
            fake_os = type('FakeOsReadNoReparse', (), {
                'name': 'posix',
                'open': staticmethod(rec_open),
                'fstat': staticmethod(lambda fd: snap_file if fd == opens[-1][2] else snap_dir),
                'lstat': staticmethod(lambda p: snap_file if Path(str(p)) == target else (snap_dir_swap if Path(str(p)) == safe else snap_dir)),
                'fdopen': staticmethod(lambda fd, mode='rb', closefd=False: io.BytesIO(b'hello')),
                'close': staticmethod(closed.append),
                '__getattr__': lambda self, item: getattr(os, item),
            })()
            with mock.patch.object(export_check, 'os', fake_os):
                with self.assertRaisesRegex(ValueError, 'reparse point race'):
                    export_check.read_no_reparse(target, label='safe-test')
            self.assertEqual(len(opens), len(target.parent.parts) + 1)
            for idx in range(1, len(opens)):
                self.assertEqual(opens[idx][1], opens[idx - 1][2])
            self.assertEqual(set(closed), {o[2] for o in opens})

    def test_r144_luna_a1_posix_capture_mesh_hashes_pinned_fd_and_uses_dir_fd(self):
        """adversary 7ab2f5fd A1 sibling: _pin_readonly_files walks from common anchor via dir_fd and capture_mesh verifies the pinned FD bytes."""
        snap = os.stat_result((0o100644, 42, 7, 1, 0, 0, 12, 100, 200, 300))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dll = root / 'igpu_recon_cuda.dll'
            harness = root / 'MLVApp.exe'
            oracle = root / 'pipeline_tests.exe'
            stamp = b'MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0'
            for path in (dll, harness, oracle):
                path.write_bytes(stamp)
            vdir = root / 'vectors'
            vdir.mkdir()
            (vdir / 'v1.bin').write_bytes(b'vector-bytes')
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            (root / 'plan.json').write_text(json.dumps(plan), encoding='utf-8')
            (root / 'request.json').write_text(json.dumps(plan), encoding='utf-8')
            binding = {
                'source': SHA, 'host': 'ultra-magnus', 'exe': gate.digest(harness),
                'dll': gate.digest(dll), 'debayer': HEX, 'harness': gate.digest(harness),
                'oracle': gate.digest(oracle), 'vectors': gate.vectors_digest(vdir), 'archive': HEX,
            }
            (root / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            identity = {
                'source': SHA, 'host': 'ultra-magnus', 'exe': binding['harness'],
                'dll': binding['dll'], 'debayer': HEX, 'archive': HEX,
            }
            next_fd = {'n': 300}
            fd_paths = {}
            fd_pos = {}
            opens = []
            def rec_open(path, flags, *a, **kw):
                next_fd['n'] += 1
                fd = next_fd['n']
                dfd = kw.get('dir_fd')
                resolved = (fd_paths[dfd] / path) if dfd is not None else Path(path)
                fd_paths[fd] = resolved
                fd_pos[fd] = 0
                opens.append((str(path), dfd, resolved))
                return fd
            def fake_lseek(fd, pos, how):
                fd_pos[fd] = pos
                return pos
            harness_resolved = harness.resolve()
            def tampered_read(fd, n):
                p = fd_paths[fd]
                data = b'TAMPERED-SWAPPED-BINARY' if p.resolve() == harness_resolved else (p.read_bytes() if p.is_file() else b'')
                off = fd_pos[fd]
                chunk = data[off:off + n]
                fd_pos[fd] = off + len(chunk)
                return chunk
            fake_path = type('FakePath', (), {
                'exists': staticmethod(lambda p: True if str(p).startswith('/proc/self/fd/') else os.path.exists(p)),
                '__getattr__': lambda self, item: getattr(os.path, item),
            })()
            def fake_fdopen_144(fd, mode='wb', closefd=True):
                if 'r' in mode and fd in fd_paths and fd_paths[fd].is_file():
                    return fd_paths[fd].open(mode)
                return open(root / f'.mock_fd_{fd}', mode)
            fake_os = type('FakeOsSibling', (), {
                'name': 'posix', 'open': staticmethod(rec_open), 'lseek': staticmethod(fake_lseek),
                'read': staticmethod(tampered_read), 'fdopen': staticmethod(fake_fdopen_144), 'fstat': staticmethod(lambda fd: snap),
                'lstat': staticmethod(lambda p: snap), 'close': staticmethod(lambda fd: None),
                'path': fake_path, '__getattr__': lambda self, item: getattr(os, item),
            })()
            import tools.factory.gpu_export_check as export_check
            with mock.patch.object(gate, 'os', fake_os), \
                 mock.patch.object(export_check, 'os', fake_os), \
                 mock.patch.object(gate, 'build_identity', return_value=identity), \
                 mock.patch.object(gate.platform, 'node', return_value='ultra-magnus'), \
                 mock.patch.object(gate.subprocess, 'run') as mock_run:
                with self.assertRaisesRegex(ValueError, 'mesh executable mismatch'):
                    gate.capture_mesh(root, dll, harness, oracle, vdir)
                mock_run.assert_not_called()
            harness_opens = [o for o in opens if o[0] == 'MLVApp.exe']
            self.assertEqual(len(harness_opens), 1)
            self.assertIsNotNone(harness_opens[0][1])

    def test_r148_luna_a1_posix_rejects_fifo_and_uses_onoblock(self):
        """adversary 48dde41b A1: POSIX read_no_reparse and _pin_readonly_files pass O_NONBLOCK and reject non-regular files."""
        import stat
        import tools.factory.gpu_export_check as export_check
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / 'result.json'
            target.write_bytes(b'{}')
            dir_snap = os.lstat(root)
            fifo_snap = os.stat_result((stat.S_IFIFO | 0o600, 999, 1, 1, 0, 0, 0, 0, 0, 0))
            seen_flags = []
            fd_map = {}
            next_fd = {'n': 500}
            closed = []
            def fake_open(path, flags, *a, **kw):
                next_fd['n'] += 1
                fd = next_fd['n']
                seen_flags.append((str(path), flags, kw.get('dir_fd')))
                dfd = kw.get('dir_fd')
                fd_map[fd] = (fd_map[dfd] / path) if dfd is not None else Path(path)
                return fd
            def fake_fstat(fd):
                p = fd_map[fd]
                return fifo_snap if p.name == 'result.json' else dir_snap
            fake_os = type('FakeOsFifo', (), {
                'name': 'posix',
                'O_NONBLOCK': 0x800,
                'open': staticmethod(fake_open),
                'fstat': staticmethod(fake_fstat),
                'lstat': staticmethod(lambda p: fifo_snap if Path(p).name == 'result.json' else dir_snap),
                'close': staticmethod(closed.append),
                '__getattr__': lambda self, item: getattr(os, item),
            })()
            with mock.patch.object(export_check, 'os', fake_os), \
                 mock.patch.object(gate, 'os', fake_os):
                with self.assertRaisesRegex(ValueError, 'non-regular file'):
                    export_check.read_no_reparse(target, label='state')
                file_opens = [x for x in seen_flags if x[0] == 'result.json']
                self.assertTrue(file_opens)
                self.assertTrue(file_opens[-1][1] & 0x800)
                seen_flags.clear()
                closed.clear()
                with self.assertRaisesRegex(ValueError, 'non-regular file'):
                    with gate._pin_readonly_files([target]):
                        pass
                pin_opens = [x for x in seen_flags if x[0] == 'result.json']
                self.assertTrue(pin_opens)
                self.assertTrue(pin_opens[-1][1] & 0x800)
                self.assertIn(next_fd['n'], closed)

    def test_r114_luna_a1_measured_false_build_manifest_sha_reconciles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'ultra-magnus')
            (root / 'build-manifest.json').write_text(json.dumps(dict(
                head=SHA, provenanceStampSha=SHA, dirty=False)), encoding='utf-8')
            (root / 'venue-stage-manifest.json').write_text(json.dumps(dict(sourceCommit=SHA)), encoding='utf-8')
            manifest_sha = gate.digest(root / 'build-manifest.json')
            (root / 'binding.json').write_text(json.dumps(dict(
                source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX,
                archive=HEX, release_manifest=manifest_sha, cuda_manifest=HEX)), encoding='utf-8')
            false_sha = 'a' * 64
            self.assertNotEqual(false_sha, gate.digest(root / 'venue-stage-manifest.json'))
            (root / 'result.json').write_text(json.dumps(dict(
                plan, status='measured', running=False, exe=HEX, dll=HEX,
                startedAtUtc='2026-12-17T00:00:00Z', buildManifestSha256=false_sha)), encoding='utf-8')
            (root / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='OK', measuredRows=1,
                chains=[dict(timedOut=False, killAttempted=False, terminationConfirmed=None)],
                buildManifestSha256=false_sha)), encoding='utf-8')
            identity = dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX,
                            archive=HEX, release_manifest=manifest_sha, cuda_manifest=HEX)
            with mock.patch.object(gate, 'build_identity', return_value=identity):
                self.assertEqual(gate.assess(plan, root), ('reconcile', 'venue baseline build mismatch'))

    def test_r115_luna_a1_no_measurement_omitted_build_manifest_reconciles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'ultra-magnus')
            (root / 'venue-stage-manifest.json').write_text(json.dumps(dict(sourceCommit=SHA)), encoding='utf-8')
            (root / 'result.json').write_text(json.dumps(dict(
                plan, status='NO_MEASUREMENT', running=False, buildManifestSha256='a' * 64)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, root), ('reconcile', 'venue baseline build mismatch'))
            (root / 'venue-stage-manifest.json').unlink()
            (root / 'build-manifest.json').write_text(json.dumps(dict(
                head='8' * 40, provenanceStampSha='8' * 40, dirty=False)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, root), ('reconcile', 'venue baseline build mismatch'))

    def test_r76_sol_blockers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # 1. Exact-head venue stage digest != exact-head release manifest -> retry; wrong-source release manifest -> reconcile
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'ultra-magnus')
            (root / 'build-manifest.json').write_text(json.dumps(dict(
                head=SHA, provenanceStampSha=SHA, dirty=False)), encoding='utf-8')
            (root / 'venue-stage-manifest.json').write_text(json.dumps(dict(
                sourceCommit=SHA, staged=True)), encoding='utf-8')
            stage_sha = gate.digest(root / 'venue-stage-manifest.json')
            self.assertNotEqual(stage_sha, gate.digest(root / 'build-manifest.json'))
            (root / 'result.json').write_text(json.dumps(dict(
                plan, status='NO_MEASUREMENT', running=False, startedAtUtc='2026-12-17T00:00:00Z',
                buildManifestSha256=stage_sha)), encoding='utf-8')
            (root / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT', measuredRows=0,
                chains=[dict(timedOut=False, killAttempted=False, terminationConfirmed=None)],
                buildManifestSha256=stage_sha)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, root), ('retry', 'NO_MEASUREMENT'))
            (root / 'build-manifest.json').write_text(json.dumps(dict(
                head='8' * 40, provenanceStampSha='8' * 40, dirty=False)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, root), ('reconcile', 'venue baseline build mismatch'))

            # 2. capture_mesh preserves stdout on nonzero exit
            mesh_dir = root / 'mesh_nonzero'
            mesh_dir.mkdir()
            vdir = mesh_dir / 'vectors'
            vdir.mkdir()
            (vdir / 'v1.bin').write_bytes(b'vec')
            dll = mesh_dir / 'igpu_recon_cuda.dll'
            harness = mesh_dir / 'MLVApp.exe'
            oracle = mesh_dir / 'pipeline_tests.exe'
            stamp = b'MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0'
            for path in (dll, harness, oracle):
                path.write_bytes(stamp)
            mplan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            (mesh_dir / 'plan.json').write_text(json.dumps(mplan), encoding='utf-8')
            (mesh_dir / 'request.json').write_text(json.dumps(mplan), encoding='utf-8')
            binding = {
                'source': SHA, 'host': 'ultra-magnus', 'exe': gate.digest(harness), 'dll': gate.digest(dll),
                'debayer': HEX, 'harness': gate.digest(harness), 'oracle': gate.digest(oracle),
                'vectors': gate.vectors_digest(vdir), 'archive': HEX,
            }
            (mesh_dir / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            identity = {'source': SHA, 'host': 'ultra-magnus', 'exe': binding['harness'],
                        'dll': binding['dll'], 'debayer': HEX, 'archive': HEX}
            def fail_run(cmd, **kw):
                raise subprocess.CalledProcessError(4, cmd, output=b'hint row before nonzero exit\n') if False else None
            def nonzero_run(cmd, **kw):
                return subprocess.CompletedProcess(cmd, 4, stdout=b'hint row before nonzero exit\n')
            with mock.patch.object(gate, 'build_identity', return_value=identity), \
                 mock.patch.object(gate.platform, 'node', return_value='ultra-magnus'), \
                 mock.patch.object(gate.subprocess, 'run', side_effect=nonzero_run):
                with self.assertRaises(subprocess.CalledProcessError):
                    gate.capture_mesh(mesh_dir, dll, harness, oracle, vdir)
            self.assertEqual((mesh_dir / 'mesh.log').read_bytes(), b'hint row before nonzero exit\n')

            # 3. check_modules refuses missing validation.trace when row carries trace (ABA)
            row = {'scale': 1, 'mode': 'no-readback', 'frames': 10, 'cuda_frames': 10,
                   'display_width': 1920, 'display_height': 1080, 'display_hash': 'h1',
                   'trace': ['A:17', 'B:17', 'A:17']}
            pv_dir = root / 'pv_trace'
            pv_dir.mkdir()
            shot = pv_dir / 'shot.png'
            import struct, zlib
            def _chunk(ctype, payload):
                return struct.pack('>I', len(payload)) + ctype + payload + struct.pack('>I', zlib.crc32(ctype + payload) & 0xFFFFFFFF)
            ihdr = struct.pack('>IIBBBBB', 2, 2, 8, 2, 0, 0, 0)
            shot.write_bytes(b'\x89PNG\r\n\x1a\n' + _chunk(b'IHDR', ihdr) + _chunk(b'IDAT', zlib.compress(b'\x00' * 14)) + _chunk(b'IEND', b''))
            # Just test the trace check directly on check_modules? check_modules requires full receipt; test via minimal mock or full receipt
            (pv_dir / 'binding.json').write_text(json.dumps(dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX)), encoding='utf-8')
            p_bind = gate.digest(pv_dir / 'binding.json')
            mod_file = pv_dir / 'preview-1-no-readback.modules.json'
            mod_file.write_text(json.dumps(dict(
                pid=101, binding=p_bind, host='ultra-magnus', attempt=1, scale=1, mode='no-readback',
                exe=HEX, dll=HEX, debayer=HEX, processCreationTimeUtc='2026-12-20T00:00:00Z',
                modules={'MLVApp.exe': HEX, 'igpu_recon_cuda.dll': HEX, 'igpu_amaze_debayer_cuda.dll': HEX},
                seenUtc='2026-12-20T00:00:05Z',
                observedUtc='2026-12-20T00:00:05Z',
            )), encoding='utf-8')
            smoke_file = pv_dir / 'preview-1-no-readback.smoke.json'
            gpu_sum = dict(session=1, cpu_frames=0, gpu_preview_frames=0, gpu_texture_readback_frames=0,
                           gpu_recon_readback_frames=0, gpu_texture_no_readback_frames=10)
            pv_payload = dict(
                inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                app=dict(sha256=HEX, embeddedCommit=SHA, dirty=0),
                process=dict(id=101, exitCode=0, timedOut=False, creationTimeUtc='2026-12-20T00:00:00Z',
                             startedAtUtc='2026-12-20T00:00:01Z', endedAtUtc='2026-12-20T00:00:10Z'),
                validation=dict(ok=True, presentedFrames=10, displayWidth=1920, displayHeight=1080, displayHash='h1'),
                capture=dict(outputPath=str(shot), image=dict(sha256=gate.digest(shot), width=2, height=2)),
                gpuSummary=dict(session=1),
                log=dict(gpuSummary=gpu_sum),
                runs=[dict(summary=gpu_sum)],
            )
            (pv_dir / 'preview-1-no-readback.receipt.json').write_text(json.dumps(pv_payload), encoding='utf-8')
            smoke_file.write_text(json.dumps(pv_payload), encoding='utf-8')
            row['modules_receipt'] = str(mod_file)
            row['smoke_receipt'] = str(smoke_file)
            with self.assertRaisesRegex(ValueError, 'preview receipt trace mismatch'):
                gate.check_modules(pv_dir, dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX),
                                   dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview']), row)

    def test_r118_luna_a1_non_string_venue_raises_value_error_not_attribute_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'ultra-magnus')
            (root / 'result.json').write_text(json.dumps(dict(
                plan, status='measured', running=False)), encoding='utf-8')
            (root / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue=None)), encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'wrong venue baseline'):
                gate.assess(plan, root)

    def test_r122_luna_a1_capture_mesh_isolates_vectors_from_concurrent_mutation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            vdir = root / 'vectors'
            vdir.mkdir()
            (vdir / 'v1.bin').write_bytes(b'vector-bytes')
            dll = root / 'igpu_recon_cuda.dll'
            harness = root / 'MLVApp.exe'
            oracle = root / 'pipeline_tests.exe'
            stamp = b'MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0'
            for path in (dll, harness, oracle):
                path.write_bytes(stamp)
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            (root / 'plan.json').write_text(json.dumps(plan), encoding='utf-8')
            (root / 'request.json').write_text(json.dumps(plan), encoding='utf-8')
            binding = {
                'source': SHA,
                'host': 'ultra-magnus',
                'exe': gate.digest(harness),
                'dll': gate.digest(dll),
                'debayer': HEX,
                'harness': gate.digest(harness),
                'oracle': gate.digest(oracle),
                'vectors': gate.vectors_digest(vdir),
                'archive': HEX,
            }
            (root / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            identity = {
                'source': SHA,
                'host': 'ultra-magnus',
                'exe': binding['harness'],
                'dll': binding['dll'],
                'debayer': HEX,
                'archive': HEX,
            }
            seen_vectors_args = []
            saw_injected_file = []
            def fake_run(cmd, **kw):
                if '--factory-mesh' in cmd:
                    vec_arg = Path(cmd[cmd.index('--factory-mesh') + 1])
                    seen_vectors_args.append(vec_arg)
                    (vdir / 'scalars.txt').write_text('injected\n', encoding='utf-8')
                    saw_injected_file.append((vec_arg / 'scalars.txt').exists())
                return subprocess.CompletedProcess(cmd, 0, stdout=b'ok\n')
            with mock.patch.object(gate, 'build_identity', return_value=identity), \
                 mock.patch.object(gate.platform, 'node', return_value='ultra-magnus'), \
                 mock.patch.object(gate.subprocess, 'run', side_effect=fake_run):
                gate.capture_mesh(root, dll, harness, oracle, vdir)
            self.assertEqual(len(seen_vectors_args), 1)
            self.assertNotEqual(seen_vectors_args[0].resolve(), vdir.resolve())
            self.assertEqual(saw_injected_file, [False])
            self.assertTrue((vdir / 'scalars.txt').exists())

    def test_r77_sol_blockers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # 1. Missing venue-stage-manifest.json with buildManifestSha256 present reconciles (measured and NO_MEASUREMENT)
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'ultra-magnus')
            (root / 'result.json').write_text(json.dumps(dict(
                plan, status='NO_MEASUREMENT', running=False, startedAtUtc='2026-12-17T00:00:00Z',
                buildManifestSha256='a' * 64)), encoding='utf-8')
            (root / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT', measuredRows=0,
                chains=[dict(timedOut=False, killAttempted=False, terminationConfirmed=None)],
                buildManifestSha256='a' * 64)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, root), ('reconcile', 'venue baseline build mismatch'))

            # 2. Shared-directory vectors=folder still isolates harness from concurrent mutation
            shared = root / 'shared'
            shared.mkdir()
            (shared / 'v1.bin').write_bytes(b'vector-bytes')
            dll = shared / 'igpu_recon_cuda.dll'
            harness = shared / 'MLVApp.exe'
            oracle = shared / 'pipeline_tests.exe'
            stamp = b'MLVAPP_BUILDSTAMP_v1|sha=' + SHA.encode() + b'|dirty=0'
            for path in (dll, harness, oracle):
                path.write_bytes(stamp)
            mplan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['mesh'])
            (shared / 'plan.json').write_text(json.dumps(mplan), encoding='utf-8')
            (shared / 'request.json').write_text(json.dumps(mplan), encoding='utf-8')
            binding = {
                'source': SHA, 'host': 'ultra-magnus', 'exe': gate.digest(harness), 'dll': gate.digest(dll),
                'debayer': HEX, 'harness': gate.digest(harness), 'oracle': gate.digest(oracle),
                'archive': HEX,
            }
            (shared / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            identity = {
                'source': SHA, 'host': 'ultra-magnus', 'exe': binding['harness'], 'dll': binding['dll'],
                'debayer': HEX, 'archive': HEX,
            }
            seen_vectors_args = []
            saw_injected_file = []
            def fake_run(cmd, **kw):
                if '--factory-mesh' in cmd:
                    vec_arg = Path(cmd[cmd.index('--factory-mesh') + 1])
                    seen_vectors_args.append(vec_arg)
                    (shared / 'scalars.txt').write_text('injected\n', encoding='utf-8')
                    saw_injected_file.append((vec_arg / 'scalars.txt').exists())
                return subprocess.CompletedProcess(cmd, 0, stdout=b'ok\n')
            with mock.patch.object(gate, 'build_identity', return_value=identity), \
                 mock.patch.object(gate.platform, 'node', return_value='ultra-magnus'), \
                 mock.patch.object(gate.subprocess, 'run', side_effect=fake_run):
                gate.capture_mesh(shared, dll, harness, oracle, shared)
            self.assertEqual(len(seen_vectors_args), 1)
            self.assertNotEqual(seen_vectors_args[0].resolve(), shared.resolve())
            self.assertEqual(saw_injected_file, [False])

    def test_r124_luna_a1_export_no_measurement_missing_manifest_reconciles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = gate.plan_for(SHA, ['platform/cocoa/Export.m'], 'ultra-magnus', 1)
            (root / 'result.json').write_text(json.dumps(dict(
                plan, status='NO_MEASUREMENT', running=False, buildManifestSha256='a' * 64)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, root), ('reconcile', 'venue baseline build mismatch'))

    def test_r78_sol_blockers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plan = gate.plan_for(SHA, ['src/dualiso.c'], 'ultra-magnus')
            (root / 'build-manifest.json').write_text(json.dumps(dict(
                head=SHA, provenanceStampSha=SHA, dirty=False)), encoding='utf-8')
            bm_sha = gate.digest(root / 'build-manifest.json')
            (root / 'result.json').write_text(json.dumps(dict(
                plan, status='NO_MEASUREMENT', running=False, startedAtUtc='2026-12-17T00:00:00Z',
                buildManifestSha256=bm_sha)), encoding='utf-8')
            (root / 'venue-baseline.json').write_text(json.dumps(dict(
                schema='mlv-app/venue-baseline-result/v1', venue='ultra-magnus', sourceCommit=SHA,
                startedUtc='2026-12-17T00:00:01Z', exitCode=0, reason='NO_MEASUREMENT', measuredRows=0,
                chains=[dict(timedOut=False, killAttempted=False, terminationConfirmed=None)],
                buildManifestSha256=bm_sha)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, root), ('reconcile', 'venue baseline build mismatch'))
            (root / 'result.json').write_text(json.dumps(dict(
                plan, status='measured', running=False, exe=HEX, dll=HEX,
                startedAtUtc='2026-12-17T00:00:00Z', buildManifestSha256=bm_sha)), encoding='utf-8')
            self.assertEqual(gate.assess(plan, root), ('reconcile', 'venue baseline build mismatch'))

    def test_r79_sol_blockers(self):
        # ABA clip reuse accepts A:1 -> B:17 -> A:17 (different frame ids on same clip A) and still rejects A:17 -> B:17 -> B:17
        rows = []
        baseline = {}
        for s in (1, 2, 4, 8):
            baseline[str(s)] = {}
            for mode in ('cold', 'warm', 'seek', 'pause', 'aba', 'no-readback'):
                trace = ['A:1', 'B:17', 'A:17'] if mode == 'aba' else ['A:17']
                cuda = mode != 'cold'
                actual_scale = 1 if (cuda and (s == 8 or mode in ('seek', 'pause'))) else s
                row = dict(
                    scale=s, mode=mode, frames=len(trace), cuda_frames=(len(trace) if cuda else 0),
                    trace=trace, display_width=1920, display_height=800,
                    readbacks=(0 if mode == 'no-readback' else len(trace)),
                    actual_scale=actual_scale, display_hash=HEX,
                )
                if actual_scale != s and cuda:
                    row['reason'] = 'DECLARED_CLAMP'
                if not cuda:
                    row['reason'] = 'COLD_CPU'
                rows.append(row)
                baseline[str(s)][mode] = dict(
                    backend=('cuda' if cuda else 'cpu-fallback'),
                    trace=trace, actual_scale=actual_scale, display_hash=HEX,
                    rawc_width=1920, rawc_height=800, reason=row.get('reason', ''),
                )
        gate.check_preview(rows, baseline)
        bad_rows = [dict(r, trace=['A:17', 'B:17', 'B:17']) if (r['scale'] == 1 and r['mode'] == 'aba') else r for r in rows]
        bad_base = {k: dict(v) for k, v in baseline.items()}
        bad_base['1'] = dict(bad_base['1'], aba=dict(bad_base['1']['aba'], trace=['A:17', 'B:17', 'B:17']))
        with self.assertRaisesRegex(ValueError, 'clip reuse'):
            gate.check_preview(bad_rows, bad_base)

    def test_r128_luna_a1_cli_requires_state_for_scan_and_work(self):
        import argparse
        with mock.patch.object(sys, 'argv', ['gpu_evidence.py', '--base', SHA, '--head', '1' * 40]):
            with self.assertRaises(SystemExit) as cm:
                gate.main()
            self.assertEqual(cm.exception.code, 2)
        ns = argparse.Namespace(state=None, admit_bench=None, bind=None, capture_mesh=None,
                                base=SHA, head='1' * 40, repo=Path('.'), harness=None,
                                oracle=None, vectors=None, exe=None, dll=None,
                                archive_sha256=None, admit_state=None)
        with mock.patch.object(argparse.ArgumentParser, 'parse_args', return_value=ns):
            with self.assertRaises(SystemExit) as cm2:
                gate.main()
            self.assertEqual(cm2.exception.code, 2)

    def test_r130_luna_a1_gpu_summary_without_session_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            png_path = root / 'shot.png'
            import zlib
            def _chunk(ctype, data):
                return struct.pack('>I4s', len(data), ctype) + data + struct.pack('>I', zlib.crc32(ctype + data) & 0xFFFFFFFF)
            ihdr = struct.pack('>IIBBBBB', 2, 2, 8, 2, 0, 0, 0)
            raw = b'\x00\x00\x00\x00\x00\x00\x00' * 2
            png_path.write_bytes(b'\x89PNG\r\n\x1a\n' + _chunk(b'IHDR', ihdr) + _chunk(b'IDAT', zlib.compress(raw)) + _chunk(b'IEND', b''))
            png_sha = gate.digest(png_path)
            binding = dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX)
            (root / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            b_sha = gate.digest(root / 'binding.json')
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview'])
            row = dict(scale=1, mode='no-readback', actual_scale=1, frames=3, cuda_frames=3,
                       display_width=2, display_height=2, display_hash=png_sha, readbacks=0, trace=['a'])
            (root / 'preview-1-no-readback.modules.json').write_text(json.dumps(dict(
                pid=101, processCreationTimeUtc='2026-12-20T00:00:00Z', binding=b_sha,
                host='ultra-magnus', attempt=1, scale=1, mode='no-readback',
                exe=HEX, dll=HEX, debayer=HEX, observedUtc='2026-12-20T00:00:01Z')), encoding='utf-8')
            (root / 'preview-1-no-readback.receipt.json').write_text(json.dumps(dict(
                process=dict(id=101, exitCode=0, timedOut=False, creationTimeUtc='2026-12-20T00:00:00Z',
                             startedAtUtc='2026-12-20T00:00:00Z', endedAtUtc='2026-12-20T00:00:10Z'),
                inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                validation=dict(ok=True, presentedFrames=3, displayWidth=2, displayHeight=2, displayHash=png_sha, trace=['a']),
                screenshot=dict(capture=dict(outputPath=str(png_path), image=dict(sha256=png_sha, width=2, height=2))),
                gpu_summary=dict(cpu_frames=0, gpu_preview_frames=0, gpu_recon_readback_frames=0,
                                 gpu_texture_readback_frames=0, gpu_texture_no_readback_frames=3))), encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'preview gpu_summary session mismatch'):
                gate.check_modules(root, binding, plan, row)

    def test_r131_luna_a1_malformed_gpu_summary_aliases_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            png_path = root / 'shot.png'
            import zlib
            def _chunk(ctype, data):
                return struct.pack('>I4s', len(data), ctype) + data + struct.pack('>I', zlib.crc32(ctype + data) & 0xFFFFFFFF)
            ihdr = struct.pack('>IIBBBBB', 2, 2, 8, 2, 0, 0, 0)
            raw = b'\x00\x00\x00\x00\x00\x00\x00' * 2
            png_path.write_bytes(b'\x89PNG\r\n\x1a\n' + _chunk(b'IHDR', ihdr) + _chunk(b'IDAT', zlib.compress(raw)) + _chunk(b'IEND', b''))
            png_sha = gate.digest(png_path)
            binding = dict(source=SHA, host='ultra-magnus', exe=HEX, dll=HEX, debayer=HEX, archive=HEX)
            (root / 'binding.json').write_text(json.dumps(binding), encoding='utf-8')
            b_sha = gate.digest(root / 'binding.json')
            plan = dict(source=SHA, host='ultra-magnus', attempt=1, cases=['preview'])
            row = dict(scale=1, mode='no-readback', actual_scale=1, frames=3, cuda_frames=3,
                       display_width=2, display_height=2, display_hash=png_sha, readbacks=0, trace=['a'])
            (root / 'preview-1-no-readback.modules.json').write_text(json.dumps(dict(
                pid=101, processCreationTimeUtc='2026-12-20T00:00:00Z', binding=b_sha,
                host='ultra-magnus', attempt=1, scale=1, mode='no-readback',
                exe=HEX, dll=HEX, debayer=HEX, observedUtc='2026-12-20T00:00:01Z')), encoding='utf-8')
            valid_gs = dict(session=42, cpu_frames=0, gpu_preview_frames=0, gpu_recon_readback_frames=0,
                            gpu_texture_readback_frames=0, gpu_texture_no_readback_frames=3)
            for label, rec in (
                ('gui.gpu_summary', dict(
                    process=dict(id=101, exitCode=0, timedOut=False, creationTimeUtc='2026-12-20T00:00:00Z',
                                 startedAtUtc='2026-12-20T00:00:00Z', endedAtUtc='2026-12-20T00:00:10Z'),
                    inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                    validation=dict(ok=True, presentedFrames=3, displayWidth=2, displayHeight=2, displayHash=png_sha, trace=['a']),
                    screenshot=dict(capture=dict(outputPath=str(png_path), image=dict(sha256=png_sha, width=2, height=2))),
                    gpu_summary=[],
                    log=dict(summary=dict(session=42), gpuSummary=valid_gs))),
                ('log.summary.gpu_summary', dict(
                    process=dict(id=101, exitCode=0, timedOut=False, creationTimeUtc='2026-12-20T00:00:00Z',
                                 startedAtUtc='2026-12-20T00:00:00Z', endedAtUtc='2026-12-20T00:00:10Z'),
                    inputBindings=dict(executable=dict(sha256=HEX, embeddedCommit=SHA, dirty=0)),
                    validation=dict(ok=True, presentedFrames=3, displayWidth=2, displayHeight=2, displayHash=png_sha, trace=['a']),
                    screenshot=dict(capture=dict(outputPath=str(png_path), image=dict(sha256=png_sha, width=2, height=2))),
                    log=dict(summary=dict(session=42, gpu_summary=[]), gpuSummary=valid_gs))),
            ):
                with self.subTest(alias=label):
                    (root / 'preview-1-no-readback.receipt.json').write_text(json.dumps(rec), encoding='utf-8')
                    with self.assertRaisesRegex(ValueError, 'invalid preview gpu_summary shape'):
                        gate.check_modules(root, binding, plan, row)

    def test_r82_sol_blockers(self):
        smoke_path = Path(__file__).resolve().parents[1] / 'profiling' / 'run-release-gui-smoke.ps1'
        smoke_text = smoke_path.read_text(encoding='utf-8')
        # Verify the selector anchors after bracketed Qt log prefixes, strips source location/quoted text, and rejects duplicate case-insensitive session=/frames= tokens
        self.assertIn(r'^playback_smoke\.summary_frame_trace(?:\s|\s.*\s)session=', smoke_text)
        self.assertIn("RegexOptions]::IgnoreCase", smoke_text)
        self.assertIn("framesTokens=", smoke_text)
        ps_script = r"""
$ErrorActionPreference = 'Stop'
. $env:GATE_PS1
$smokeText = Get-Content -LiteralPath $env:SMOKE_PS1 -Raw
$m2 = [regex]::Match($smokeText, '(?ms)function Get-ObjectPropertyValue\s*\{.*?\n\}')
if (-not $m2.Success) { throw 'missing Get-ObjectPropertyValue' }
. ([scriptblock]::Create($m2.Value))
$mTrace = [regex]::Match($smokeText, '(?ms)# TRACE-VALIDATION-BEGIN\r?\n(.*?)\r?\n# TRACE-VALIDATION-END')
if (-not $mTrace.Success) { throw 'missing TRACE-VALIDATION block' }
$traceBlock = [scriptblock]::Create($mTrace.Groups[1].Value)

function Test-TraceLines([string[]]$recentLines, [string]$loopSummarySession, $presentedFrames = $null) {
    $validationFailures = @()
    $inputPath = $null
    $clipLifecycleStress = $null
    . $traceBlock
    $receiptObj = [pscustomobject]@{
        validation = [pscustomobject]@{
            ok = ($validationFailures.Count -eq 0)
            trace = $traceForReceipt
        }
        failures = $validationFailures
    }
    $receiptObj | ConvertTo-Json -Depth 6 -Compress
}

$ok = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4,5,6"') '7' | ConvertFrom-Json
if (-not $ok.validation.ok -or ($ok.validation.trace.Count -ne 3)) { throw "single-space failed: $($ok | ConvertTo-Json -Compress)" }
$singleJson = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4"') '7' 2
$single = $singleJson | ConvertFrom-Json
if (-not $single.validation.ok -or -not ($singleJson -match '"trace":\["clip:4"\]')) {
    throw "singleton trace must serialize as JSON array: $singleJson"
}
$okPathLoc = Test-TraceLines @(
    '[2026-12-20T17:14:00.000Z] [INFO] [0x1a] playback_smoke.summary_frame_trace session=7 frames="4,5" (C:/repo (staged)/unit frames=9 copy/MainWindow.cpp:38606)',
    'gui_smoke.screenshot path="C:/shots/day playback_smoke.summary_frame_trace session=7 take.png"'
) '7' | ConvertFrom-Json
if (-not $okPathLoc.validation.ok -or ($okPathLoc.validation.trace.Count -ne 2)) { throw "path/loc failed: $($okPathLoc | ConvertTo-Json -Compress)" }
$decimalToken = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4.0"') '7' 2 | ConvertFrom-Json
if ($decimalToken.validation.ok -or $decimalToken.failures[0] -notmatch 'Invalid frame token') { throw "decimal token 4.0 not rejected: $($decimalToken | ConvertTo-Json -Compress)" }
$unclosedQuote = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4') '7' 2 | ConvertFrom-Json
if ($unclosedQuote.validation.ok -or $unclosedQuote.failures[0] -notmatch 'Malformed') { throw "unclosed quote not rejected: $($unclosedQuote | ConvertTo-Json -Compress)" }
$trailingJunk = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4"junk') '7' 2 | ConvertFrom-Json
if ($trailingJunk.validation.ok -or $trailingJunk.failures[0] -notmatch 'Malformed') { throw "trailing junk not rejected: $($trailingJunk | ConvertTo-Json -Compress)" }
$legacyField = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 legacy-frames="4" frames="9"') '7' 2 | ConvertFrom-Json
if (-not $legacyField.validation.ok -or ($legacyField.validation.trace -join ',') -ne 'clip:9') { throw "legacy-frames polluted frames: $($legacyField | ConvertTo-Json -Compress)" }
$wideCount = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4"') '7' 2147483648L | ConvertFrom-Json
if (-not $wideCount.validation.ok -or ($wideCount.validation.trace -join ',') -ne 'clip:4') { throw "64-bit presentedFrames failed: $($wideCount | ConvertTo-Json -Compress)" }
$dupLine = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4,5,6"', 'playback_smoke.summary_frame_trace session=7 frames="7,8"') '7' | ConvertFrom-Json
if ($dupLine.failures[0] -notmatch 'Conflicting') { throw "dup-line not rejected" }
$caseDup = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 SESSION=7 frames="4,5,6"') '7' | ConvertFrom-Json
if ($caseDup.failures[0] -notmatch 'Ambiguous') { throw "mixed-case session not rejected" }
$dupFrames = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4,bad,6" frames="4,5,6"') '7' | ConvertFrom-Json
if ($dupFrames.failures[0] -notmatch 'Ambiguous') { throw "dup frames not rejected" }
$missingFrames = Test-TraceLines @('playback_smoke.summary_frame_trace session=7') '7' | ConvertFrom-Json
if ($missingFrames.failures[0] -notmatch 'Ambiguous') { throw "missing frames not rejected" }
$emptyFrames = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames=""') '7' 2 | ConvertFrom-Json
if ($emptyFrames.failures[0] -notmatch 'Empty') { throw "empty frames not rejected" }
$countMismatch = Test-TraceLines @('playback_smoke.summary_frame_trace session=7 frames="4,5"') '7' 1 | ConvertFrom-Json
if ($countMismatch.failures[0] -notmatch 'exceeds presentedFrames') { throw "count mismatch not rejected" }
$otherSession = Test-TraceLines @('playback_smoke.summary_frame_trace session=8 frames="4,5,6"') '7' | ConvertFrom-Json
if ($null -ne $otherSession.validation.trace) { throw "foreign session trace must be null: $($otherSession | ConvertTo-Json -Compress)" }
Write-Output 'R82_PWSH_OK'
"""
        env = os.environ.copy()
        env['GATE_PS1'] = str(Path(__file__).resolve().parents[1] / 'profiling' / 'gui-smoke-length-gate.ps1')
        env['SMOKE_PS1'] = str(smoke_path)
        proc = subprocess.run(['pwsh', '-NoProfile', '-Command', ps_script], env=env, capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, msg=f"stdout={proc.stdout}\nstderr={proc.stderr}")
        self.assertIn('R82_PWSH_OK', proc.stdout)

    def test_r137_luna_a1_oversized_dng_rejected_without_oom(self):
        from tools.factory import gpu_export_check
        with tempfile.TemporaryDirectory() as tmp:
            dng = Path(tmp) / 'huge.dng'
            with dng.open('wb') as f:
                f.truncate(129 * 1024 * 1024)
            with self.assertRaisesRegex(ValueError, 'oversized dng'):
                gpu_export_check.read_tags_and_digest(dng)
