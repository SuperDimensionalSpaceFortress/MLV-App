"""Plan exact-revision GPU bench cards, check evidence and route retry/repair work."""
import argparse
import contextlib
import ctypes
from datetime import datetime
import hashlib
import json
import math
import os
import platform
import re
import stat
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

if __package__:
    from .gpu_export_check import CLIP_HASH, check_tags, digest, open_dir_chain_posix, read_no_reparse, read_tags_and_digest, reject_reparse_ancestors, require, saved_curve_check, verify_export
    from .gpu_fixture import recipe_for
else:
    from gpu_export_check import CLIP_HASH, check_tags, digest, open_dir_chain_posix, read_no_reparse, read_tags_and_digest, reject_reparse_ancestors, require, saved_curve_check, verify_export
    from gpu_fixture import recipe_for

HOSTS = ('ultra-magnus', 'bachelor')
ORACLES = ('GreenBalanceReadsOneStabilizedPlaneAcrossThreads',
           'PreviewHistogramKeepsBlackAndRecoversClippedRampFromLowRows')
HEX = re.compile('[0-9a-f]{64}')
# The typed reason a preview case is held when no approved reference existed at planning time.
PREVIEW_REFERENCE_ABSENT = 'PREVIEW_REFERENCE_ABSENT'
_NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0) if os.name == 'nt' else 0


def _is_strict_int(value):
    return type(value) is int


def _no_duplicate_keys(pairs):
    obj = {}
    for key, value in pairs:
        require(key not in obj, f'duplicate JSON key: {key}')
        obj[key] = value
    return obj


def _load_json_strict(text):
    return json.loads(text, object_pairs_hook=_no_duplicate_keys)


def affected(paths):
    cases = set()
    for path in paths:
        p = path.lower().replace('\\', '/')
        if p in ('tools/build-release.ps1', 'tools/install-qtprofileplatform.ps1', 'tools/open-qtplatformholds.ps1'):
            cases.add('preview')
            continue
        if p.startswith('pixel_maps/') and p.endswith('.fpm'):
            cases.update(('mesh', 'export', 'preview'))
            continue
        if p.startswith('tools/profiling/dual-venue/legs/') and p.endswith('.json'):
            cases.add('preview')
            continue
        if p.startswith('platform/cocoa/'):
            cases.add('export')
            continue
        if not p.startswith(('src/', 'platform/qt/', 'tools/gpu/', 'tools/profiling/',
                             'tools/factory/', 'tests/pipeline/')):
            continue
        if not p.endswith(('.c', '.cc', '.cpp', '.cxx', '.inc', '.cu', '.cuh', '.h', '.hpp', '.glsl', '.frag',
                           '.vert', '.comp', '.cl', '.inl', '.pri', '.ps1', '.py', '.psm1', '.pro', '.marxml',
                           '.map', '.ui', '.qrc', '.fpm', '.m', '.mm')):
            continue
        if p.startswith('platform/qt/avir/') or p == 'platform/qt/zebrathresholds.h':
            cases.add('preview')
        if p.startswith('platform/qt/') and p.endswith(('.pri', '.pro')):
            cases.update(('mesh', 'export', 'preview'))
        if p.startswith('platform/qt/') and p.endswith(('.ui', '.qrc')):
            cases.add('preview')
        # Shared processing includes demosaicers, CA correction and SIMD
        # includes. A filename alone cannot rule out a display or export change.
        if p.startswith('src/'):
            cases.update(('mesh', 'export', 'preview'))
        if p.startswith('tools/factory/gpu-') or (p.startswith('tools/factory/') and re.search('gpu|bench|evidence', p)):
            cases.update(('mesh', 'export', 'preview'))
        if re.search('dual_?iso|recon|llraw|video_mlv|gpu_|gpu/|shframestate|demosaic|debayer|'
                     'processing|mlv_object|pixel|raw|cuda|cache|amaze|look_?assist', p):
            cases.update(('mesh', 'export', 'preview'))
        if re.search('export|batch|receipt|dng|lj92|codec|compression', p):
            cases.add('export')
        if re.search('playback|mainwindow|render|texture|viewport|display|frame|scheduler|'
                     'prefetch|glcompute|shader|gpu|preview|slider|curves|huevsdiagram|'
                     'receiptsettings|decodeworker|stretchfactors|graphicszoomview|'
                     'run-release-gui-smoke|gui-smoke-process-boundary|invoke-venuebaseline', p):
            cases.add('preview')
    return sorted(cases)


def profile_ok(p, gpu, sha, compressed, max_ms=None):
    require(p['build_id'] == p['machineFingerprint']['build_sha'] == sha and
            _is_strict_int(p['frame_count']) and p['frame_count'] == len(p['frames']) == 16, 'profile identity')
    for key in ('attempted', 'replaced', 'trusted', 'skipped'):
        expected = 16 if (gpu != (key == 'skipped')) else 0
        val = p['gpu_export_' + key + '_frames']
        require(_is_strict_int(val) and val == expected, key + ' count')
    for i, r in enumerate(p['frames']):
        require(_is_strict_int(r['frame_index']) and r['frame_index'] == i and
                r['success'] is True and _is_strict_int(r['gpu_export_rc']) and r['gpu_export_rc'] == 0 and
                r['raw_output_state'] == ('compressed_raw' if compressed else 'uncompressed_raw') and
                all(r['gpu_export_' + k] is gpu for k in ('attempted', 'replaced', 'trusted')),
                'wrong backend frame ' + str(i))
    for k in ('frame_total_ms', 'llrawproc_dual_iso_ms', 'raw_read_decode_unpack_ms'):
        stage = p['stages'][k]
        value = stage['avg_ms']
        upper = max_ms if max_ms is not None else 86400000.0
        if max_ms is not None and stage['avg_ms'] * 16 > upper:
            raise ValueError('stage exceeds trial duration ' + k)
        require(stage.get('samples') in (None, 16) and ('samples' not in stage or stage['samples'] == 16), 'incomplete timing ' + k)
        require(type(value) in (int, float) and (type(value) is int or math.isfinite(value)) and 0 < value <= upper, 'invalid timing ' + k)
    frame_total = p['stages']['frame_total_ms']['avg_ms']
    require(p['stages']['llrawproc_dual_iso_ms']['avg_ms'] <= frame_total * 1.05 + 1e-6
            and p['stages']['raw_read_decode_unpack_ms']['avg_ms'] <= frame_total * 1.05 + 1e-6,
            'stage exceeds frame total')


def _read_safe_bytes(root, target, max_bytes=None):
    _reject_reparse_point(root, target)
    raw = read_no_reparse(target, label='state', max_bytes=max_bytes)
    _reject_reparse_point(root, target)
    return raw


def _read_safe_text(root, target, encoding='utf-8'):
    return _read_safe_bytes(root, target).decode(encoding)


def _read_verified(path, expected_sha256):
    raw = read_no_reparse(path, label='evidence')
    require(hashlib.sha256(raw).hexdigest() == expected_sha256, f'changed evidence: {path.name}')
    return raw


def fixture(folder, binding, attempt=None):
    data = _load_json_strict(_read_safe_text(folder, folder / 'matrix.json'))
    expected_id = dict(source=binding['source'], exe=binding['exe'],
                       dll=binding['dll'], clip=CLIP_HASH, host=binding['host'].upper())
    actual_id = dict(data['identity'])
    if attempt is not None:
        actual_attempt = actual_id.pop('attempt', None)
        require(_is_strict_int(actual_attempt) and actual_attempt == attempt, 'wrong attempt')
    require(actual_id == expected_id, 'build or host')
    expected = {'amaze-lossless-' + k for k in ('saved', 'off', 'sampled', 'resume', 'invalid', 'fresh')}
    expected.update(('amaze-uncompressed-saved', 'mean-lossless-saved', 'mean-uncompressed-saved'))
    rows = {r['name']: r for r in data['rows']}
    require(len(rows) == len(data['rows']) and set(rows) ==
            {k + '-' + a for k in expected for a in ('cpu', 'cuda')}, 'incomplete matrix')
    for name, row in rows.items():
        duration = row['seconds']
        require(type(duration) in (int, float) and (type(duration) is int or math.isfinite(duration)) and 0 < duration <= 86400.0, 'invalid duration')
        profile = folder / (name + '.json')
        log = folder / (name + '.log')
        receipt = folder / (name + '.marxml')
        _reject_reparse_point(folder, profile)
        _reject_reparse_point(folder, log)
        _reject_reparse_point(folder, receipt)
        method, codec, mode, arm = name.split('-')
        profile_raw = _read_verified(profile, row['profile'])
        log_raw = _read_verified(log, row['log'])
        receipt_raw = _read_verified(receipt, row['sidecar'])
        require(receipt_raw.decode('utf-8').replace('\r\n', '\n') == recipe_for(mode, method == 'mean'), 'changed evidence')
        text = log_raw.decode('utf-8').replace('\r\n', '\n')
        require(re.search(r'(?:^|\s)disoAveraging=' + str(int(method == 'mean')) + r'(?:\s|$)', text) is not None and
                'DONE input exported=16 skipped=0' in text and
                f" la={int(mode != 'off')}" in row['levels'], 'wrong mode')
        if mode in ('saved', 'resume', 'fresh'):
            require('source=saved keyframes=2 dynamic=true' in text and ' dyn=' in row['levels'],
                    'ignored saved curve')
            check_tags([{int(k): v for k, v in t.items()} for t in row['tags']], mode)
        if mode in ('invalid', 'sampled'):
            require('source=sampled' in text and 'source=saved' not in text, 'wrong curve source')
        profile_ok(_load_json_strict(profile_raw.decode('utf-8')), arm == 'cuda', binding['source'], codec == 'lossless', max_ms=duration * 1000.0)
        require(len(row['hashes']) == 16 and all(HEX.fullmatch(h) for h in row['hashes']), 'files')
        dng_dir = folder / name / 'input'
        if dng_dir.exists() or dng_dir.is_symlink():
            _reject_reparse_point(folder, dng_dir)
        dngs = sorted(dng_dir.glob('*.dng')) if dng_dir.is_dir() else []
        require(len(dngs) == 16, 'files')
        for p in dngs:
            _reject_reparse_point(folder, p)
        expected_comp = 1 if codec == 'uncompressed' else 7
        parsed_dngs = [read_tags_and_digest(p, expected_compression=expected_comp, expected_width=1808, expected_height=2268, expected_bps=16) for p in dngs]
        require([h for _, h in parsed_dngs] == row['hashes'], 'files')
        disk_tags = [t for t, _ in parsed_dngs]
        if mode in ('saved', 'resume', 'fresh'):
            require(len(row['tags']) == 16 and disk_tags == [{int(k): tuple(v) for k, v in t.items()} for t in row['tags']],
                    'dng tags mismatch')
    for case in expected:
        a, b = rows[case + '-cpu'], rows[case + '-cuda']
        require(all(a[k] == b[k] for k in ('sidecar', 'levels', 'hashes', 'tags')), 'route mismatch ' + case)
    def images(mode):
        return rows['amaze-lossless-' + mode + '-cpu']['hashes']
    saved_curve_check(images('saved'), images('resume'), images('fresh'))
    require(images('sampled') == images('invalid') and images('off') != images('saved'), 'controls')


def check_mesh(log):
    lines = [ln.strip() for ln in log.splitlines() if ln.strip()]
    require(bool(lines) and log.count('[dll_test] factory mesh 20 byte-identical repeats PASS') == 1 and
            re.fullmatch(r'\[dll_test\] RESULT: PASS(?:\s+\([^)\r\n]*\))?', lines[-1]) is not None and
            sum(1 for ln in lines if '[dll_test] RESULT: PASS' in ln) == 1 and
            'RESULT: FAIL' not in log, 'mesh harness')
    rows = [r for r in log.splitlines() if r.startswith('repeat 1920 x 512 hint=')]
    require(len(rows) == 3, 'mesh case count')
    for hint in range(3):
        require(sum(r.startswith(f'repeat 1920 x 512 hint={hint} differs=0/20 peak=0 ')
                    and 'firstVsLast neq=0 ' in r for r in rows) == 1, 'unstable mesh ' + str(hint))
    require(len({r.split('hash=')[-1] for r in rows}) == 2, 'flat control')
    hashes = {int(r.split('hint=')[1][0]): r.split('hash=')[-1] for r in rows}
    require(hashes[0] == hashes[2] != hashes[1] and
            all(re.fullmatch('[0-9a-f]{16}', h) for h in hashes.values()), 'wrong hint')


def check_oracles(log):
    lines = log.splitlines()
    require(not any('[FAIL]' in line for line in lines), 'failed oracle')
    for case in ORACLES:
        require(lines.count('[PASS] DualIsoPipeline.' + case) == 1, 'oracle ' + case)
    summaries = [line for line in lines if line.startswith('[SUMMARY] ')]
    require(len(summaries) == 1
            and re.fullmatch(r'\[SUMMARY\] tests=2 assertions=[1-9]\d* skipped=0 failed=0', summaries[0]) is not None,
            'oracle summary')


def check_preview(rows, baseline):
    cases = {(s, mode) for s in (1, 2, 4, 8)
             for mode in ('cold', 'warm', 'seek', 'pause', 'aba', 'no-readback')}
    require(len(rows) == len(cases) and {(r['scale'], r['mode']) for r in rows} == cases, 'preview coverage')
    for r in rows:
        pin = baseline[str(r['scale'])][r['mode']]
        cuda = pin['backend'] == 'cuda'
        # MainWindowGpuPreviewPolicy honours 2x/4x only during active texture
        # playback. At 8x the no-readback route always presents full resolution.
        clamped = cuda and r['actual_scale'] != r['scale']
        if clamped:
            require(r['actual_scale'] == 1 and (r['scale'] == 8 or r['mode'] in ('seek', 'pause'))
                    and pin.get('reason') == 'DECLARED_CLAMP'
                    and r.get('reason') == pin['reason'], 'unexpected scale clamp')
        if r['mode'] == 'no-readback' and r['scale'] == 8:
            require(clamped, '8x texture route must be clamped')
        require(pin['backend'] in ('cuda', 'cpu-fallback') and
                type(r['frames']) is int and type(r['cuda_frames']) is int and r['cuda_frames'] >= 0 and
                (cuda or (r['mode'] != 'no-readback' and r['reason'] == pin['reason'] != '')) and
                r['frames'] == len(r['trace']) >= (3 if r['mode'] == 'aba' else 1) and
                isinstance(r['trace'], list) and all(isinstance(x, str) and x for x in r['trace']) and
                type(r['display_width']) is int and type(r['display_height']) is int and
                type(r['readbacks']) is int and r['readbacks'] >= 0 and
                type(r['actual_scale']) is int and r['actual_scale'] > 0 and
                r['cuda_frames'] == r['frames'] * cuda and r['trace'] == pin['trace'] and
                r['actual_scale'] == pin['actual_scale'] and
                r['display_hash'] == pin['display_hash'] != '0'*64 and HEX.fullmatch(r['display_hash']) and
                pin['rawc_height'] == r['display_height'] > 1 and
                pin['rawc_width'] == r['display_width'] > 1 and
                (r['mode'] != 'no-readback' or r['readbacks'] == 0), 'presentation regression')
        if r['mode'] == 'aba':
            a, b, c = r['trace'][:3]
            ca, cb, cc = (x.rsplit(':', 1)[0] for x in (a, b, c))
            require(ca == cc and ca != cb, 'clip reuse')


def _reject_reparse_point(root, target):
    """Ensure root, its ancestors, target, and every existing component under root are real directories/files, not junctions or symlinks."""
    abs_root = reject_reparse_ancestors(root, label='state')
    resolved_root = abs_root.resolve()
    current = root
    for part in target.relative_to(root).parts:
        current = current / part
        if current.exists() or current.is_symlink():
            if current.is_symlink():
                raise ValueError('reparse point under state: ' + str(current))
            attrs = getattr(current.lstat(), 'st_file_attributes', 0)
            if attrs & 0x400:
                raise ValueError('reparse point under state: ' + str(current))
    resolved_target = target.resolve()
    if resolved_target != resolved_root and resolved_root not in resolved_target.parents:
        raise ValueError('path escapes state root: ' + str(target))


def vectors_digest(vectors):
    vroot = Path(vectors)
    _reject_reparse_point(vroot, vroot)
    if not vroot.is_dir():
        raise ValueError('vectors must be a directory')
    for p in sorted(vroot.rglob('*')):
        _reject_reparse_point(vroot, p)
    root = vroot.resolve(strict=True)
    h = hashlib.sha256()
    files = sorted(p for p in root.rglob('*') if p.is_file())
    require(bool(files), 'empty vectors directory')
    for p in files:
        rel = p.relative_to(root).as_posix().encode('utf-8')
        h.update(rel + b'\0' + _read_safe_bytes(root, p) + b'\0')
    return h.hexdigest()


def _parse_utc(value):
    require(isinstance(value, str) and bool(value), 'missing timestamp')
    dt = datetime.fromisoformat(value.replace('Z', '+00:00'))
    require(dt.tzinfo is not None and dt.utcoffset() is not None, 'naive timestamp')
    return dt


def _check_png(raw_png, expected_w, expected_h):
    max_png_bytes = 128 * 1024 * 1024
    max_ancillary_bytes = 16 * 1024 * 1024
    require(len(raw_png) <= max_png_bytes and raw_png.startswith(b'\x89PNG\r\n\x1a\n'),
            'preview screenshot file mismatch')
    mv = memoryview(raw_png)
    pos = 8
    idat = bytearray()
    saw_ihdr = False
    saw_plte = False
    saw_idat = False
    idat_ended = False
    saw_iend = False
    need_plte = False
    expected_bytes = None
    stride = None
    ancillary_total = 0
    ancillary_sizes = {b'gAMA': 4, b'cHRM': 32, b'pHYs': 9, b'sRGB': 1}
    while pos + 12 <= len(raw_png):
        length, ctype = struct.unpack_from('>I4s', raw_png, pos)
        end = pos + 12 + length
        require(end <= len(raw_png), 'preview screenshot file mismatch')
        crc_actual = zlib.crc32(mv[pos + 4:pos + 8 + length]) & 0xFFFFFFFF
        crc_expected, = struct.unpack_from('>I', raw_png, pos + 8 + length)
        require(crc_actual == crc_expected, 'preview screenshot file mismatch')
        payload = mv[pos + 8:pos + 8 + length]
        if not saw_ihdr:
            require(ctype == b'IHDR' and length == 13, 'preview screenshot file mismatch')
            w, h, bit_depth, color_type, comp, filt, interlace = struct.unpack_from('>IIBBBBB', payload, 0)
            channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
            depths = {0: (1, 2, 4, 8, 16), 2: (8, 16), 3: (1, 2, 4, 8), 4: (8, 16), 6: (8, 16)}
            require((w, h) == (expected_w, expected_h)
                    and color_type in depths and bit_depth in depths[color_type]
                    and comp == 0 and filt == 0 and interlace == 0,
                    'preview screenshot file mismatch')
            need_plte = (color_type == 3)
            stride = 1 + (w * channels[color_type] * bit_depth + 7) // 8
            expected_bytes = h * stride
            require(w <= 16384 and h <= 16384 and expected_bytes <= 128 * 1024 * 1024,
                    'preview screenshot file mismatch')
            saw_ihdr = True
        elif ctype == b'PLTE':
            require(not saw_plte and not saw_idat and not saw_iend and length % 3 == 0 and 3 <= length <= 768,
                    'preview screenshot file mismatch')
            saw_plte = True
        elif ctype == b'IDAT':
            require(not idat_ended and not saw_iend and (not need_plte or saw_plte),
                    'preview screenshot file mismatch')
            require(len(idat) + length <= max_png_bytes, 'preview screenshot file mismatch')
            saw_idat = True
            idat.extend(payload)
        elif ctype == b'IEND':
            require(length == 0 and end == len(raw_png), 'preview screenshot file mismatch')
            saw_iend = True
        elif (ctype[0] & 0x20) == 0:
            raise ValueError('preview screenshot file mismatch')
        else:
            if saw_idat:
                idat_ended = True
            ancillary_total += length
            require(ancillary_total <= max_ancillary_bytes, 'preview screenshot file mismatch')
            if ctype in ancillary_sizes:
                require(length == ancillary_sizes[ctype], 'preview screenshot file mismatch')
        pos = end
    require(saw_ihdr and saw_iend and (not need_plte or saw_plte) and pos == len(raw_png) and len(idat) > 0,
            'preview screenshot file mismatch')
    try:
        decomp = zlib.decompressobj()
        raw_pixels = decomp.decompress(bytes(idat), expected_bytes)
        if not decomp.unconsumed_tail and not decomp.eof:
            raw_pixels += decomp.flush(max(1, expected_bytes - len(raw_pixels)))
    except (zlib.error, MemoryError) as exc:
        raise ValueError('preview screenshot file mismatch') from exc
    require(decomp.eof and not decomp.unconsumed_tail and not decomp.unused_data and len(raw_pixels) == expected_bytes,
            'preview screenshot file mismatch')
    require(all(b <= 4 for b in raw_pixels[::stride]), 'preview screenshot file mismatch')


def _is_occupied_dir(folder):
    known_meta = {
        'request.json', 'result.json', 'assessment.json', 'binding.json',
        'venue-baseline.json', 'recon-manifest.json', 'preview-reference.json',
    }
    return (any((folder / name).exists() for name in (
            'mesh.log', 'oracles.log', 'mesh-run.json', 'matrix.json',
            'amaze-lossless-saved-cpu.json', 'long.log', 'timings.json', 'input.MLV'))
            or any(folder.glob('preview-*.receipt.json'))
            or any(folder.glob('preview-*.modules.json'))
            or any(p.name.lower() not in known_meta and re.match(r'^(amaze|mean)-(lossless|uncompressed)-', p.name, re.I)
                   for p in folder.iterdir()))


def check_modules(folder, binding, plan, row):
    # Called only after check_preview has limited scale and mode to the known grid.
    prefix = folder / f"preview-{row['scale']}-{row['mode']}"
    modules = _load_json_strict(_read_safe_text(folder, prefix.with_suffix('.modules.json'), encoding='utf-8-sig'))
    gui = _load_json_strict(_read_safe_text(folder, prefix.with_suffix('.receipt.json'), encoding='utf-8-sig'))
    process = gui['process']
    app = gui['inputBindings']['executable']
    start, seen, end = (_parse_utc(s)
                        for s in (process['startedAtUtc'], modules['observedUtc'], process['endedAtUtc']))
    for exit_key in ('exitedAtUtc', 'exitObservedAtUtc'):
        if exit_key in process:
            exited = _parse_utc(process[exit_key])
            end = min(end, exited)
    validation = gui['validation']
    presented = validation.get('presentedFrames')
    require(type(presented) is int and presented >= row['frames'], 'insufficient presented frames')
    if 'creationTimeUtc' in process or 'processCreationTimeUtc' in modules:
        require(process.get('creationTimeUtc') and process.get('creationTimeUtc') == modules.get('processCreationTimeUtc'),
                'process creation identity mismatch')
    scale_candidates = [
        validation.get('scale'),
        gui.get('visualQuality', {}).get('scaleActiveLast'),
        gui.get('log', {}).get('summary', {}).get('scale_active_last'),
    ]
    observed_scales = [s for s in scale_candidates if s is not None]
    if observed_scales:
        require(all(_is_strict_int(s) and s == row['actual_scale'] for s in observed_scales),
                'preview receipt scale mismatch')
    vq = gui.get('visualQuality')
    requested_scales = [s for s in (
        vq.get('scaleRequestStart') if isinstance(vq, dict) else None,
        vq.get('scaleRequestLast') if isinstance(vq, dict) else None,
    ) if s is not None]
    if requested_scales:
        require(all(_is_strict_int(s) and s == row['scale'] for s in requested_scales), 'preview receipt requested scale mismatch')
    capture = gui.get('screenshot', {}).get('capture', {})
    capture_image = capture.get('image') if isinstance(capture, dict) else None
    if isinstance(capture_image, dict) and 'display_hash' in row:
        img_sha = capture_image.get('sha256')
        require(isinstance(img_sha, str) and img_sha.lower() == row['display_hash'],
                'preview receipt screenshot hash mismatch')
        require(capture_image.get('width') == row['display_width']
                and capture_image.get('height') == row['display_height'],
                'preview receipt screenshot dimensions mismatch')
        if isinstance(capture.get('outputPath'), str) and capture['outputPath']:
            out_path = Path(capture['outputPath'])
            require(out_path.is_file(), 'missing preview screenshot file')
            require(out_path.lstat().st_size <= 128 * 1024 * 1024, 'preview screenshot file mismatch')
            raw_png = _read_safe_bytes(folder if folder in out_path.parents else out_path, out_path,
                                       max_bytes=128 * 1024 * 1024)
            _check_png(raw_png, row['display_width'], row['display_height'])
            require(hashlib.sha256(raw_png).hexdigest() == row['display_hash'],
                    'preview screenshot file mismatch')
    log_obj = gui.get('log', {})
    if isinstance(log_obj, dict) and 'gpuSummary' in log_obj:
        require(isinstance(log_obj.get('gpuSummary'), dict), 'invalid preview gpuSummary shape')
    if 'gpu_summary' in gui:
        require(isinstance(gui.get('gpu_summary'), dict), 'invalid preview gpu_summary shape')
    summary_obj = log_obj.get('summary') if isinstance(log_obj, dict) else None
    if isinstance(summary_obj, dict) and 'gpu_summary' in summary_obj:
        require(isinstance(summary_obj.get('gpu_summary'), dict), 'invalid preview gpu_summary shape')
    s_sess = summary_obj.get('session') if isinstance(summary_obj, dict) else None
    gpu_summary_candidates = [s for s in (
        gui.get('gpu_summary'),
        log_obj.get('gpuSummary') if isinstance(log_obj, dict) else None,
        summary_obj.get('gpu_summary') if isinstance(summary_obj, dict) else None,
    ) if isinstance(s, dict)]
    summary_keys = ('cpu_frames', 'gpu_preview_frames', 'gpu_recon_readback_frames',
                    'gpu_texture_readback_frames', 'gpu_texture_no_readback_frames')
    for candidate in gpu_summary_candidates:
        require(all(k in candidate and _is_strict_int(candidate[k]) and candidate[k] >= 0 for k in summary_keys),
                'invalid preview gpu_summary count')
    if len(gpu_summary_candidates) > 1:
        require(all({k: s[k] for k in summary_keys} == {k: gpu_summary_candidates[0][k] for k in summary_keys}
                    and s == gpu_summary_candidates[0] for s in gpu_summary_candidates[1:]),
                'conflicting preview gpu_summary')
    gpu_summary = gpu_summary_candidates[0] if gpu_summary_candidates else None
    if isinstance(gpu_summary, dict):
        if row['cuda_frames'] > 0:
            cpu_frames = gpu_summary['cpu_frames']
            require(cpu_frames == 0, 'preview used cpu fallback')
            recon_counts = [gpu_summary[k] for k in summary_keys[2:]]
            recon_total = sum(recon_counts)
            require(recon_total >= row['frames'], 'preview missing cuda reconstruction frames')
        else:
            cpu_frames = gpu_summary['cpu_frames']
            gpu_counts = [gpu_summary[k] for k in summary_keys[1:]]
            require(cpu_frames >= row['frames'] and all(v == 0 for v in gpu_counts),
                    'preview cpu-fallback used gpu')
        if row['mode'] == 'no-readback' and row['cuda_frames'] > 0:
            gpv = gpu_summary['gpu_preview_frames']
            trb = gpu_summary['gpu_texture_readback_frames']
            rrb = gpu_summary['gpu_recon_readback_frames']
            nrb = gpu_summary['gpu_texture_no_readback_frames']
            require(gpv == 0 and trb == 0 and rrb == 0 and nrb >= row['frames'],
                    'preview no-readback used readback')
    if 'displayWidth' in validation or 'displayHeight' in validation:
        require(validation.get('displayWidth') == row['display_width']
                and validation.get('displayHeight') == row['display_height'], 'preview receipt dimensions mismatch')
    if 'displayHash' in validation:
        require(validation['displayHash'] == row['display_hash'], 'preview receipt hash mismatch')
    if 'trace' in row or 'trace' in validation:
        require('trace' in row and isinstance(validation.get('trace'), list)
                and validation['trace'] == row['trace'],
                'preview receipt trace mismatch')
    if 'display_hash' in row:
        require(isinstance(capture_image, dict), 'missing preview image attestation')
    require(validation['ok'] is True
            and _is_strict_int(process.get('exitCode')) and process['exitCode'] == 0
            and process.get('timedOut') is False
            and _is_strict_int(process.get('id')) and _is_strict_int(modules.get('pid'))
            and process['id'] == modules['pid'] > 0 and start <= seen <= end
            and modules['binding'] == digest(folder / 'binding.json')
            and modules['host'] == plan['host']
            and _is_strict_int(modules.get('attempt')) and modules['attempt'] == plan['attempt']
            and _is_strict_int(modules.get('scale')) and modules['scale'] == row['scale'] and modules['mode'] == row['mode']
            and modules['exe'] == app['sha256'].lower() == binding['exe']
            and app['embeddedCommit'] == plan['source'] and _is_strict_int(app.get('dirty')) and app['dirty'] == 0, 'preview process mismatch')
    log_gpu_summary = gui.get('log', {}).get('gpuSummary')
    for candidate in gpu_summary_candidates:
        g_sess = candidate.get('session')
        require(_is_strict_int(s_sess) and _is_strict_int(g_sess) and s_sess == g_sess,
                f'preview gpu_summary session mismatch: summary={s_sess} gpuSummary={g_sess}')
    if 'display_hash' in row:
        require(isinstance(capture.get('outputPath'), str) and bool(capture['outputPath']),
                'missing preview screenshot path')
        require(isinstance(gpu_summary, dict), 'missing preview gpu_summary')
        require(process.get('creationTimeUtc') and process.get('creationTimeUtc') == modules.get('processCreationTimeUtc'),
                'process creation identity mismatch')
        require(bool(observed_scales), 'missing preview receipt scale')
    elif row['mode'] == 'no-readback' and row['cuda_frames'] > 0:
        require(isinstance(gpu_summary, dict), 'missing preview gpu_summary')
    if row.get('actual_scale', row['scale']) != row['scale']:
        require(isinstance(vq, dict)
                and _is_strict_int(vq.get('scaleRequestStart'))
                and _is_strict_int(vq.get('scaleRequestLast')),
                'missing preview receipt requested scale')
    for key in ('dll', 'debayer'):
        require(modules[key] == binding[key] or (not row['cuda_frames'] and modules[key] is None),
                'wrong preview module ' + key)


def build_identity(plan, folder, archive):
    """Read the compiler and CUDA builder receipts independently of the run."""
    app, pair = folder / 'build-manifest.json', folder / 'recon-manifest.json'
    build = _load_json_strict(_read_safe_text(folder, app, encoding='utf-8-sig'))
    cuda = _load_json_strict(_read_safe_text(folder, pair, encoding='utf-8-sig'))
    source = plan['source']
    describe = build.get('describe')
    require(re.fullmatch('[a-f0-9]{40}', source) and plan['host'] in HOSTS and
            build['head'] == build['provenanceStampSha'] == source and
            build['dirty'] is False and
            _is_strict_int(build['provenanceStampDirty']) and build['provenanceStampDirty'] == 0 and
            build['provenanceStampShaMatchesHead'] is True and build['selfContained'] is True and
            isinstance(describe, str) and not describe.endswith('-dirty') and
            (describe == source or describe.endswith('-g' + source)),
            f'unverified release: head={source} describe={describe!r}')
    require(cuda['schema'] == 'mlvapp.playback-attr-3-cuda-dll-pair-manifest.v1' and
            cuda['sourceCommit'] == source and HEX.fullmatch(archive) and
            cuda['sourceArchiveSha256'].lower() == archive, 'wrong CUDA source')
    parity = cuda['reconBackendScript']
    require(_is_strict_int(parity.get('exitCode')) and parity['exitCode'] == 0
            and parity['parityHarnessRequired'] is True and
            parity['parityHarnessPassed'] is True, 'parity not required or failed')
    exe = build['sha256'].lower()
    dll = cuda['files']['igpu_recon_cuda.dll'].lower()
    debayer = cuda['files']['igpu_amaze_debayer_cuda.dll'].lower()
    require(all(HEX.fullmatch(h) for h in (exe, dll, debayer)), 'bad artifact identity')
    identity = dict(source=source, host=plan['host'], exe=exe, dll=dll, debayer=debayer, archive=archive,
                    release_manifest=digest(app), cuda_manifest=digest(pair))
    if 'mesh' in plan['cases']:
        harness = cuda['files']['dll_test.exe'].lower()
        oracle = build['oracleSha256'].lower()
        require(HEX.fullmatch(harness) and HEX.fullmatch(oracle), 'bad mesh artifact identity')
        identity.update(harness=harness, oracle=oracle)
    return identity


def bind(folder, exe, dll, archive, harness=None, oracle=None, vectors=None):
    plan = _load_json_strict(_read_safe_text(folder, folder / 'request.json'))
    require(_valid_preview_hold(plan), 'invalid preview hold')
    binding = build_identity(plan, folder, archive.lower())
    require(digest(exe) == binding['exe'] and digest(dll) == binding['dll'], 'staged binary mismatch')
    require(digest(dll.with_name('igpu_amaze_debayer_cuda.dll')) == binding['debayer'], 'staged debayer mismatch')
    stamp = b'MLVAPP_BUILDSTAMP_v1|sha=' + plan['source'].encode() + b'|dirty=0'
    if 'mesh' in plan['cases']:
        require(harness and oracle, 'mesh needs both harness and oracle')
        require(harness.resolve() != oracle.resolve(), 'mesh harness and oracle must be distinct')
        require(digest(harness) == binding['harness'], 'staged harness mismatch')
        require(digest(oracle) == binding['oracle'], 'staged oracle mismatch')
        require(stamp in read_no_reparse(harness, label='harness'), 'missing clean stamp in harness')
        require(stamp in read_no_reparse(oracle, label='oracle'), 'missing clean stamp in oracle')
        if vectors is not None:
            binding['vectors'] = vectors_digest(vectors)
    require(stamp in read_no_reparse(exe, label='exe'), 'missing clean stamp')
    path = folder / 'binding.json'
    if path.exists():
        require(_load_json_strict(_read_safe_text(folder, path)) == binding, 'binding already exists with other evidence')
        return
    require(not (folder / 'result.json').exists(), 'late binding')
    _write_xb_pinned(path, (json.dumps(binding, indent=2) + '\n').encode('utf-8'), root=folder)


def mesh_identity(folder, binding, plan):
    identity = dict(source=plan['source'], host=plan['host'], attempt=plan['attempt'],
                    binding=digest(folder / 'binding.json'), dll=binding['dll'],
                    harness=binding['harness'], oracle=binding['oracle'])
    if 'vectors' in binding:
        identity['vectors'] = binding['vectors']
    return identity


@contextlib.contextmanager
def _staged_vectors(vectors, folder, vec_sha):
    """Copy validated vector files into a private staging directory so concurrent writers cannot mutate harness inputs."""
    if not vectors.is_dir():
        yield vectors
        return
    excluded = {'mesh.log', 'oracles.log', 'mesh.stderr.txt', 'oracles.stderr.txt', 'mesh-run.json', 'result.json'}
    with tempfile.TemporaryDirectory(prefix='mlv_vectors_') as tmp:
        staged = Path(tmp) / 'vectors'
        staged.mkdir(mode=0o700)
        for src in sorted(vectors.rglob('*')):
            _reject_reparse_point(vectors, src)
            if src.is_dir():
                continue
            rel = src.relative_to(vectors)
            if vectors.resolve() == folder.resolve() and rel.parts[0] in excluded:
                continue
            dst = staged / rel
            dst.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            dst.write_bytes(read_no_reparse(src, label='vector'))
        require(vectors_digest(staged) == vec_sha, 'mesh vectors mismatch')
        yield staged


def capture_mesh(folder, dll, harness, oracle, vectors):
    """Venue only. A failed or interrupted attempt keeps its files for reconciliation."""
    _reject_reparse_point(folder, folder / 'request.json')
    _reject_reparse_point(folder, folder / 'binding.json')
    for p in (dll, harness, oracle):
        reject_reparse_ancestors(p, label='mesh')
    _reject_reparse_point(vectors, vectors)
    folder, dll, harness, oracle, vectors = (p.resolve(strict=True)
                                             for p in (folder, dll, harness, oracle, vectors))
    plan = _load_json_strict(_read_safe_text(folder, folder / 'request.json'))
    require(_valid_preview_hold(plan), 'invalid preview hold')
    require(platform.node().lower() == plan['host'] in HOSTS, 'wrong mesh host')
    binding = _load_json_strict(_read_safe_text(folder, folder / 'binding.json'))
    identity = build_identity(plan, folder, binding['archive'])
    require('mesh' in plan['cases'] and all(binding[k] == v for k, v in identity.items()), 'mesh binding')
    vec_sha = vectors_digest(vectors)
    if 'vectors' in binding:
        require(binding['vectors'] == vec_sha, 'mesh vectors mismatch')
    record = mesh_identity(folder, binding, plan)
    if 'vectors' in binding:
        record['vectors'] = vec_sha
    files = dict(dll=dll, harness=harness, oracle=oracle)
    with _staged_vectors(vectors, folder, vec_sha) as active_vectors:
        vector_files = [p for p in sorted(active_vectors.rglob('*')) if not p.is_dir()] if active_vectors.is_dir() else [active_vectors]
        with _pin_readonly_files(list(files.values()) + vector_files) as pinned_fds, \
             _pin_directory(active_vectors, immutable=True) as vec_dir_fds:
            stamp = b'MLVAPP_BUILDSTAMP_v1|sha=' + plan['source'].encode() + b'|dirty=0'
            if os.name != 'nt':
                for req_p in (harness, oracle, dll):
                    rfd = pinned_fds.get(req_p)
                    require(rfd is not None, 'pinned executable fd missing')
                    require(os.path.exists(f'/proc/self/fd/{rfd}'), 'pinned executable fd unavailable')
                if active_vectors.is_dir():
                    require(vec_dir_fds.get(active_vectors) is not None, 'pinned vectors fd missing')
                    require(os.path.exists(f'/proc/self/fd/{vec_dir_fds[active_vectors]}'), 'pinned input fd unavailable')
                    vh = hashlib.sha256()
                    for vf in vector_files:
                        rel = vf.relative_to(active_vectors).as_posix().encode('utf-8')
                        vh.update(rel + b'\0' + _read_pinned_fd(pinned_fds[vf]) + b'\0')
                    require(vh.hexdigest() == vec_sha, 'mesh vectors mismatch')
                else:
                    require(os.path.exists(f'/proc/self/fd/{pinned_fds[active_vectors]}'), 'pinned input fd unavailable')
                harness_bytes = _read_pinned_fd(pinned_fds[harness], max_bytes=256 * 1024 * 1024)
                oracle_bytes = _read_pinned_fd(pinned_fds[oracle], max_bytes=256 * 1024 * 1024)
                require(hashlib.sha256(harness_bytes).hexdigest() == record['harness']
                        and hashlib.sha256(oracle_bytes).hexdigest() == record['oracle']
                        and _digest_pinned_fd(pinned_fds[dll]) == record['dll'], 'mesh executable mismatch')
                require(stamp in harness_bytes, 'missing clean stamp in harness')
                require(stamp in oracle_bytes, 'missing clean stamp in oracle')
            else:
                require(all(digest(p) == record[k] for k, p in files.items()), 'mesh executable mismatch')
                require((not active_vectors.is_dir()) or vectors_digest(active_vectors) == vec_sha, 'mesh vectors mismatch')
                require(stamp in read_no_reparse(harness, label='harness'), 'missing clean stamp in harness')
                require(stamp in read_no_reparse(oracle, label='oracle'), 'missing clean stamp in oracle')
            require(not any((folder / name).exists() for name in
                            ('mesh.log', 'oracles.log', 'mesh-run.json', 'result.json')), 'occupied mesh request')
            cases = ':'.join('DualIsoPipeline.' + case for case in ORACLES)
            with _pin_directory(folder) as folder_fds:
                _reject_reparse_point(folder, folder)
                for name, command in [('mesh', [harness, '--factory-mesh', active_vectors, dll]),
                                      ('oracles', [oracle, '--gtest_filter=' + cases])]:
                    log = folder / (name + '.log')
                    err_path = folder / (name + '.stderr.txt')
                    _reject_reparse_point(folder, log)
                    _reject_reparse_point(folder, err_path)
                    with _open_xb_in_dir(log, folder_fds) as out, _open_xb_in_dir(err_path, folder_fds) as err:
                        # Both commands have small, fixed outputs. Hash the child bytes directly,
                        # so a replacement log cannot supply its own digest after the process exits.
                        try:
                            run_kwargs = dict(cwd=command[0].parent, stdout=subprocess.PIPE,
                                              stderr=err, timeout=600)
                            if os.name != 'nt':
                                fd = pinned_fds.get(command[0])
                                require(fd is not None, 'pinned executable fd missing')
                                proc_fd = f'/proc/self/fd/{fd}'
                                require(os.path.exists(proc_fd), 'pinned executable fd unavailable')
                                run_kwargs['executable'] = proc_fd
                                pass_fds = [fd]
                                if name == 'mesh':
                                    vec_fd = vec_dir_fds.get(active_vectors) if active_vectors.is_dir() else pinned_fds.get(active_vectors)
                                    dll_fd = pinned_fds.get(dll)
                                    require(vec_fd is not None and dll_fd is not None, 'pinned input fd missing')
                                    vec_proc = f'/proc/self/fd/{vec_fd}'
                                    dll_proc = f'/proc/self/fd/{dll_fd}'
                                    require(os.path.exists(vec_proc) and os.path.exists(dll_proc), 'pinned input fd unavailable')
                                    command = [command[0], '--factory-mesh', Path(vec_proc), Path(dll_proc)]
                                    pass_fds.extend([vec_fd, dll_fd])
                                    pass_fds.extend(pinned_fds[vf] for vf in vector_files if vf in pinned_fds)
                                run_kwargs['pass_fds'] = tuple(dict.fromkeys(pass_fds))
                            child = subprocess.run(command, creationflags=_NO_WINDOW, **run_kwargs)
                        except subprocess.TimeoutExpired as exc:
                            if exc.stdout:
                                out.write(exc.stdout if isinstance(exc.stdout, (bytes, bytearray))
                                          else exc.stdout.encode('utf-8', errors='replace'))
                            raise
                        out.write(child.stdout)
                        child.check_returncode()
                        require(all(digest(p) == record[k] for k, p in files.items()) and
                                ((not active_vectors.is_dir()) or vectors_digest(active_vectors) == vec_sha) and
                                record['binding'] == digest(folder / 'binding.json'), 'mesh inputs changed')
                        record[name] = hashlib.sha256(child.stdout).hexdigest()
            require(all(digest(p) == record[k] for k, p in files.items()) and
                    ((not active_vectors.is_dir()) or vectors_digest(active_vectors) == vec_sha) and
                    record['binding'] == digest(folder / 'binding.json'), 'mesh inputs changed')
    publish(folder / 'mesh-run.json', record)


def _check_staged_manifest(folder, plan, result, summary):
    """Validate venue-stage-manifest.json (Invoke-VenueBaseline buildManifestSha256) and release build-manifest.json source."""
    stage_path = folder / 'venue-stage-manifest.json'
    build_path = folder / 'build-manifest.json'
    has_build_sha = ('buildManifestSha256' in result) or (summary is not None and 'buildManifestSha256' in summary)
    r_sha = result.get('buildManifestSha256')
    s_sha = summary.get('buildManifestSha256') if summary is not None else None
    expected_sha = None
    if stage_path.is_file() or stage_path.is_symlink():
        _reject_reparse_point(folder, stage_path)
        stage_doc = _load_json_strict(_read_safe_text(folder, stage_path, encoding='utf-8-sig'))
        if not isinstance(stage_doc, dict) or stage_doc.get('sourceCommit') != plan['source']:
            return 'reconcile', 'venue baseline build mismatch'
        expected_sha = digest(stage_path).lower()
    if build_path.is_file() or build_path.is_symlink():
        _reject_reparse_point(folder, build_path)
        build_doc = _load_json_strict(_read_safe_text(folder, build_path, encoding='utf-8-sig'))
        if not isinstance(build_doc, dict):
            return 'reconcile', 'venue baseline build mismatch'
        if (('head' in build_doc and build_doc.get('head') != plan['source'])
                or ('provenanceStampSha' in build_doc and build_doc.get('provenanceStampSha') != plan['source'])
                or ('dirty' in build_doc and build_doc.get('dirty') is not False)):
            return 'reconcile', 'venue baseline build mismatch'
        if expected_sha is None and result.get('status') in ('measured', 'partial') and (summary is None or summary.get('reason') != 'NO_MEASUREMENT'):
            expected_sha = digest(build_path).lower()
    if expected_sha is None and result.get('status') == 'measured' and 'preview' not in plan.get('cases', ()) and not (folder / 'venue-baseline.json').exists():
        b_path = folder / 'binding.json'
        if b_path.is_file() or b_path.is_symlink():
            _reject_reparse_point(folder, b_path)
            b_doc = _load_json_strict(_read_safe_text(folder, b_path, encoding='utf-8-sig'))
            if isinstance(b_doc, dict) and isinstance(b_doc.get('release_manifest'), str) and HEX.fullmatch(b_doc['release_manifest'].lower()):
                expected_sha = b_doc['release_manifest'].lower()
    if expected_sha is not None:
        for present, build_sha in (('buildManifestSha256' in result, r_sha),
                                   (summary is not None and 'buildManifestSha256' in summary, s_sha)):
            if present and isinstance(build_sha, str) and HEX.fullmatch(build_sha.lower()) and build_sha.lower() != expected_sha:
                return 'reconcile', 'venue baseline build mismatch'
    elif has_build_sha:
        return 'reconcile', 'venue baseline build mismatch'
    return None


def assess(plan, folder, read_only=False):
    """Markers commit completed writes. Absence is not permission to replay a job."""
    require(_valid_preview_hold(plan), 'invalid preview hold')
    _reject_reparse_point(folder, folder)
    terminal = folder / 'result.json'
    baseline = folder / 'venue-baseline.json'
    if terminal.exists() or terminal.is_symlink():
        _reject_reparse_point(folder, terminal)
    if baseline.exists() or baseline.is_symlink():
        _reject_reparse_point(folder, baseline)
    # PR 1098 r2 (adversary 040adb0f A4): a receipt path that exists but is not a regular file (a directory
    # named result.json or venue-baseline.json) is malformed state, never an absent receipt and never pending.
    for receipt in (terminal, baseline):
        if receipt.exists() and not receipt.is_file():
            return 'reconcile', 'receipt path is not a file: ' + receipt.name
    if not terminal.is_file():
        if baseline.is_file():
            return 'reconcile', 'venue baseline exists without terminal receipt'
        if _is_occupied_dir(folder):
            return 'reconcile', 'occupied request directory'
        if any(time.time() - marker.stat().st_mtime > 86400 for marker in folder.glob('GPU-BENCH-*.sent')):
            return 'reconcile', 'no terminal receipt after 24 hours'
        return 'pending', 'no terminal receipt'
    result = _load_json_strict(_read_safe_text(folder, terminal))
    require(_is_strict_int(result.get('attempt'))
            and all(result[k] == plan[k] for k in ('source', 'host', 'attempt', 'cases')), 'wrong request')
    status = result['status']
    if status in ('unknown', 'timeout') or result.get('running') is not False:
        return 'reconcile', 'unknown execution state'
    # A later chain can time out after earlier chains measured valid rows.
    # Check the venue's termination record before choosing any retry or repair.
    baseline = folder / 'venue-baseline.json'
    if baseline.exists():
        summary = _load_json_strict(_read_safe_text(folder, baseline, encoding='utf-8-sig'))
        require(isinstance(summary, dict) and summary.get('schema') == 'mlv-app/venue-baseline-result/v1' and
                isinstance(summary.get('venue'), str) and summary['venue'].lower() == plan['host'], 'wrong venue baseline')
        if summary.get('sourceCommit') is not None:
            require(summary['sourceCommit'] == plan['source'], 'wrong venue baseline source')
        elif summary.get('reason') != 'AGENT_BUSY':
            require(False, 'missing venue baseline sourceCommit')
        if summary.get('runDir'):
            if Path(summary['runDir']).resolve() != folder.resolve():
                return 'reconcile', 'venue baseline runDir mismatch'
            if result.get('runDir') and summary['runDir'] != result['runDir']:
                return 'reconcile', 'venue baseline runDir mismatch'
        s_sha = summary.get('buildManifestSha256')
        r_sha = result.get('buildManifestSha256')
        if (isinstance(s_sha, str) and HEX.fullmatch(s_sha.lower())
                and isinstance(r_sha, str) and HEX.fullmatch(r_sha.lower())):
            if s_sha.lower() != r_sha.lower():
                return 'reconcile', 'venue baseline build mismatch'
        # PR 1098 r2 (adversary 6f597941 A5): the runbook's result.json carries no startedAtUtc, so a missing
        # RESULT timestamp only blocks a MEASUREMENT claim. A confirmed busy/skipped/NO_MEASUREMENT receipt
        # retries exactly as it does with no baseline at all, so it cannot widen what it authorizes. A result
        # timestamp with no baseline one is incomplete, and a baseline startedUtc that is present must parse
        # (adversary 040adb0f A6: 'unavailable' authorized a retry); a present pair is still compared below.
        if result.get('startedAtUtc') and not summary.get('startedUtc'):
            return 'reconcile', 'incomplete venue baseline timestamp'
        if summary.get('startedUtc') and not result.get('startedAtUtc') and status not in ('busy', 'skipped', 'NO_MEASUREMENT'):
            return 'reconcile', 'incomplete venue baseline timestamp'
        if summary.get('startedUtc') is not None:
            try:
                s_start = _parse_utc(summary['startedUtc'])
            except (TypeError, ValueError, AttributeError):
                return 'reconcile', 'invalid venue baseline timestamp'
        if summary.get('startedUtc') and result.get('startedAtUtc'):
            r_start = _parse_utc(result['startedAtUtc'])
            if s_start < r_start:
                return 'reconcile', 'stale venue baseline timestamp'
        if ('buildManifestSha256' in summary) != ('buildManifestSha256' in result):
            return 'reconcile', 'venue baseline build identity incomplete'
        for present, build_sha in (('buildManifestSha256' in summary, s_sha), ('buildManifestSha256' in result, r_sha)):
            if present and (not isinstance(build_sha, str) or not HEX.fullmatch(build_sha.lower())):
                return 'reconcile', 'venue baseline build identity incomplete'
        if 'exitCode' in summary and not _is_strict_int(summary.get('exitCode')):
            require(False, 'invalid baseline')
        if 'measuredRows' in summary and (not _is_strict_int(summary.get('measuredRows')) or summary['measuredRows'] < 0):
            require(False, 'invalid baseline')
        if summary.get('reason') == 'NO_MEASUREMENT' and (
                not _is_strict_int(summary.get('measuredRows')) or summary['measuredRows'] < 0):
            require(False, 'invalid baseline')
        pre_launch_busy = summary.get('reason') == 'AGENT_BUSY' and _is_strict_int(summary.get('exitCode')) and summary.get('exitCode') == 20
        chains = summary.get('chains')
        if chains is not None and not isinstance(chains, list):
            return 'reconcile', 'invalid venue process history'
        if not pre_launch_busy:
            if not isinstance(chains, list) or (((summary.get('measuredRows') or 0) > 0 or (summary.get('exitCode') or 0) != 0) and not chains):
                return 'reconcile', 'missing venue process history'
        if isinstance(chains, list):
            for chain in chains:
                if not isinstance(chain, dict):
                    return 'reconcile', 'invalid venue process history'
                # Normal exits carry null. A timed-out or killed process needs explicit confirmation.
                confirmed = chain.get('terminationConfirmed')
                if confirmed is not True and (confirmed is not None
                                              or chain.get('timedOut') is not False
                                              or chain.get('killAttempted') is not False):
                    return 'reconcile', 'baseline process unresolved'
    else:
        summary = None
        if 'buildManifestSha256' in result:
            r_sha = result.get('buildManifestSha256')
            if not isinstance(r_sha, str) or not HEX.fullmatch(r_sha.lower()):
                return 'reconcile', 'venue baseline build identity incomplete'
    if status in ('busy', 'skipped', 'NO_MEASUREMENT'):
        if _is_occupied_dir(folder):
            return 'reconcile', 'occupied request directory'
        if summary is not None:
            if summary.get('reason') == 'OK' or summary.get('measuredRows', 0) > 0:
                return 'reconcile', 'baseline disagrees with non-measurement status'
            if summary.get('reason') not in ('AGENT_BUSY', 'NO_MEASUREMENT'):
                return 'reconcile', 'unexpected baseline reason for non-measurement status'
            if summary.get('reason') != 'AGENT_BUSY' and not chains:
                return 'reconcile', 'missing venue process history'
            if summary.get('reason') == 'AGENT_BUSY' and (
                    not _is_strict_int(summary.get('exitCode')) or summary['exitCode'] != 20):
                return 'reconcile', 'unexpected AGENT_BUSY exit code'
            if summary.get('reason') == 'NO_MEASUREMENT' and (
                    not _is_strict_int(summary.get('exitCode')) or summary['exitCode'] != 0):
                return 'reconcile', 'unexpected NO_MEASUREMENT exit code'
        if status == 'NO_MEASUREMENT' or (summary is not None and summary.get('reason') == 'NO_MEASUREMENT'):
            r_sha = result.get('buildManifestSha256')
            if not isinstance(r_sha, str) or not HEX.fullmatch(r_sha.lower()):
                return 'reconcile', 'venue baseline build identity incomplete'
        stage_err = _check_staged_manifest(folder, plan, result, summary)
        if stage_err:
            return stage_err
        return ('retry' if plan['attempt'] < 3 else 'escalate'), status
    if status not in ('measured', 'partial'):
        return 'repair', 'retain original failure and reproduce'
    if summary is not None:
        if summary['reason'] == 'NO_MEASUREMENT':
            if not chains:
                return 'reconcile', 'missing venue process history'
            if not _is_strict_int(summary.get('exitCode')) or summary['exitCode'] != 0:
                return 'reconcile', 'unexpected NO_MEASUREMENT exit code'
            if _is_occupied_dir(folder):
                return 'reconcile', 'occupied request directory'
            if _is_strict_int(summary.get('measuredRows')) and summary['measuredRows'] > 0:
                return 'reconcile', 'baseline disagrees with non-measurement status'
            r_sha = result.get('buildManifestSha256')
            if not isinstance(r_sha, str) or not HEX.fullmatch(r_sha.lower()):
                return 'reconcile', 'venue baseline build identity incomplete'
            stage_err = _check_staged_manifest(folder, plan, result, summary)
            if stage_err:
                return stage_err
            return ('retry' if plan['attempt'] < 3 else 'escalate'), 'empty baseline'
        require(_is_strict_int(summary.get('exitCode')) and summary['exitCode'] == 0
                and summary['reason'] == 'OK' and
                _is_strict_int(summary.get('measuredRows')) and summary['measuredRows'] > 0, 'invalid baseline')
        if not summary['measuredRows']:
            return ('retry' if plan['attempt'] < 3 else 'escalate'), 'empty baseline'
    binding = _load_json_strict(_read_safe_text(folder, folder / 'binding.json'))
    identity = build_identity(plan, folder, binding['archive'])
    require(all(binding[k] == v for k, v in identity.items()) and
            all(binding[k] == result[k] for k in ('exe', 'dll')),
            'source or binary mismatch')
    r_sha = result.get('buildManifestSha256')
    if not isinstance(r_sha, str) or not HEX.fullmatch(r_sha.lower()):
        return 'reconcile', 'venue baseline build identity incomplete'
    stage_err = _check_staged_manifest(folder, plan, result, summary)
    if stage_err:
        return stage_err
    if 'mesh' in plan['cases']:
        expected = mesh_identity(folder, binding, plan)
        for name, check in (('mesh', check_mesh), ('oracles', check_oracles)):
            log_path = folder / (name + '.log')
            data = _read_safe_bytes(folder, log_path)
            expected[name] = hashlib.sha256(data).hexdigest()
            check(data.decode('utf-8-sig').replace('\r\n', '\n'))
        record = _load_json_strict(_read_safe_text(folder, folder / 'mesh-run.json'))
        require(_is_strict_int(record.get('attempt')) and record == expected, 'mesh provenance mismatch')
    if 'export' in plan['cases']:
        fixture(folder, binding, attempt=plan['attempt'])
        if 'long' in binding:
            pins = dict(binding['long'], source=plan['source'], host=plan['host'])
            pins.update({'MLVApp.exe': binding['exe'], 'igpu_recon_cuda.dll': binding['dll']})
            timings = verify_export(_read_safe_text(folder, folder / 'long.log'), pins)
            if not read_only:
                publish(folder / 'timings.json', timings)
    if 'preview' in plan['cases']:
        ref = folder / 'preview-reference.json'
        if not plan.get('reference_sha256'):
            # The scan proved no approved reference existed, so this request can never verify preview.
            # Its other cases were checked above. Hold the preview case instead of opening a REPAIR per
            # revision, but only while the approved path is still provably absent. Anything there now
            # (an approval since planning included) keeps the REPAIR route.
            state_root = folder.parents[2] if len(folder.parents) >= 3 else None
            if plan.get('preview_hold') == PREVIEW_REFERENCE_ABSENT and state_root is not None and _reference_absent(
                    state_root, state_root / 'approved' / plan['host'] / 'preview-reference.json'):
                return 'held', PREVIEW_REFERENCE_ABSENT
            return 'repair', 'missing approved preview reference after checking ' + ','.join(
                case for case in plan['cases'] if case != 'preview')
        state_root = folder.parents[2] if len(folder.parents) >= 3 else None
        if state_root is not None:
            approved_ref = state_root / 'approved' / plan['host'] / 'preview-reference.json'
            if approved_ref.is_file() or approved_ref.is_symlink():
                _reject_reparse_point(state_root, approved_ref)
                require(plan['reference_sha256'] == digest(approved_ref), 'changed approved preview reference pin')
        _reject_reparse_point(folder, ref)
        ref_raw = _read_verified(ref, plan['reference_sha256'])
        check_preview(result['preview'], _load_json_strict(ref_raw.decode('utf-8-sig')))
        for row in result['preview']:
            check_modules(folder, binding, plan, row)
    require(status == 'measured', 'incomplete measurement')
    r_sha = result.get('buildManifestSha256')
    if not isinstance(r_sha, str) or not HEX.fullmatch(r_sha.lower()):
        return 'reconcile', 'venue baseline build identity incomplete'
    return 'verified', 'all requested checks passed'


def decision(plan, folder, read_only=False):
    try:
        return assess(plan, folder, read_only=read_only)
    except (ValueError, KeyError, IndexError, TypeError, OSError, AttributeError, OverflowError) as error:
        return 'repair', str(error)[:200]


def plan_for(sha, paths, host, attempt=1):
    require(re.fullmatch('[0-9a-f]{40}', sha) and host in HOSTS and _is_strict_int(attempt) and attempt in (1, 2, 3), 'request')
    return dict(source=sha, host=host, attempt=attempt, cases=affected(paths))


def _read_pinned_fd(fd, max_bytes=None):
    """Read all bytes from an open POSIX file descriptor and rewind to offset 0."""
    os.lseek(fd, 0, os.SEEK_SET)
    chunks = []
    total = 0
    try:
        while True:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            total += len(chunk)
            if max_bytes is not None and total > max_bytes:
                raise ValueError('pinned file exceeds size limit')
            chunks.append(chunk)
    finally:
        os.lseek(fd, 0, os.SEEK_SET)
    return b''.join(chunks)


def _digest_pinned_fd(fd):
    """Return lowercase SHA-256 hex digest of an open POSIX file descriptor."""
    return hashlib.sha256(_read_pinned_fd(fd)).hexdigest()


@contextlib.contextmanager
def _pin_directory(directory, root=None, immutable=False):
    """Hold non-share-delete handles for directory (and ancestors under root) on Windows."""
    targets = []
    if root is not None:
        cur = root
        targets.append(cur)
        for part in directory.relative_to(root).parts:
            cur = cur / part
            targets.append(cur)
    else:
        targets.append(directory)
        if immutable and directory.is_dir():
            targets.extend(p for p in sorted(directory.rglob('*')) if p.is_dir())
    if os.name != 'nt':
        fds = []
        opened = {}
        def _dir_snap(st):
            if immutable:
                return (st.st_dev, st.st_ino, st.st_mtime_ns, st.st_ctime_ns)
            return (st.st_dev, st.st_ino)
        try:
            abs_dir = directory if directory.is_absolute() else type(directory)(os.path.abspath(str(directory)))
            if root is not None:
                abs_root = root if root.is_absolute() else type(root)(os.path.abspath(str(root)))
                require(abs_dir == abs_root or abs_root in abs_dir.parents, 'path escapes state root: ' + str(directory))
                base_fd, _ = open_dir_chain_posix(abs_root, opened=opened, fds=fds, immutable=immutable)
                open_dir_chain_posix(abs_dir, opened=opened, fds=fds, immutable=immutable)
            else:
                open_dir_chain_posix(abs_dir, opened=opened, fds=fds, immutable=immutable)
                if immutable and directory.is_dir():
                    for sub in sorted(p for p in directory.rglob('*') if p.is_dir()):
                        abs_sub = sub if sub.is_absolute() else type(sub)(os.path.abspath(str(sub)))
                        open_dir_chain_posix(abs_sub, opened=opened, fds=fds, immutable=immutable)
            fd_map = {target: fd for target, fd, _ in fds}
            if directory not in fd_map and abs_dir in fd_map:
                fd_map[directory] = fd_map[abs_dir]
            if root is not None and root not in fd_map and abs_root in fd_map:
                fd_map[root] = fd_map[abs_root]
            yield fd_map
            for target, fd, snap in fds:
                require(
                    _dir_snap(os.fstat(fd)) == snap and _dir_snap(os.lstat(str(target))) == snap,
                    'pinned directory changed',
                )
        finally:
            for _, fd, _ in reversed(fds):
                os.close(fd)
        return
    from ctypes import wintypes
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
        wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL
    invalid = wintypes.HANDLE(-1).value
    handles = []
    share = 1 if immutable else 3
    try:
        for target in targets:
            handle = k32.CreateFileW(str(target), 0x00100001, share, None, 3, 0x02200000, None)
            if not handle or handle == invalid:
                raise ctypes.WinError(ctypes.get_last_error())
            handles.append(handle)
        yield {}
    finally:
        for handle in reversed(handles):
            k32.CloseHandle(handle)


@contextlib.contextmanager
def _pin_readonly_files(paths, root=None):
    """Hold non-share-write/delete handles for bound executables/DLLs while running."""
    if os.name != 'nt':
        file_flags = (
            os.O_RDONLY
            | getattr(os, 'O_NOFOLLOW', 0)
            | getattr(os, 'O_CLOEXEC', 0)
            | getattr(os, 'O_NONBLOCK', 0)
        )
        dir_fds = []
        dir_opened = {}
        file_fds = []
        try:
            for p in paths:
                path_obj = p if hasattr(p, 'parent') else Path(p)
                abs_parent = path_obj.parent if path_obj.parent.is_absolute() else type(path_obj.parent)(os.path.abspath(str(path_obj.parent)))
                parent_fd, _ = open_dir_chain_posix(abs_parent, opened=dir_opened, fds=dir_fds)
                fd = os.open(path_obj.name, file_flags, dir_fd=parent_fd)
                try:
                    st = os.fstat(fd)
                    require(stat.S_ISREG(st.st_mode), f'non-regular file: {path_obj}')
                except Exception:
                    try:
                        os.close(fd)
                    except OSError:
                        pass
                    raise
                file_fds.append((p, fd, (st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns)))
            yield {p: fd for p, fd, _ in file_fds}
            for dir_path, dfd, dsnap in dir_fds:
                st_dfd = os.fstat(dfd)
                st_dpath = os.lstat(str(dir_path))
                require(
                    (st_dfd.st_dev, st_dfd.st_ino) == dsnap
                    and (st_dpath.st_dev, st_dpath.st_ino) == dsnap,
                    'pinned directory changed',
                )
            for p, fd, snap in file_fds:
                st_fd = os.fstat(fd)
                st_path = os.lstat(str(p))
                require(
                    (st_fd.st_dev, st_fd.st_ino, st_fd.st_size, st_fd.st_mtime_ns, st_fd.st_ctime_ns) == snap
                    and (st_path.st_dev, st_path.st_ino, st_path.st_size, st_path.st_mtime_ns, st_path.st_ctime_ns) == snap,
                    'mesh executable mismatch',
                )
        finally:
            for _, fd, _ in reversed(file_fds):
                os.close(fd)
            for _, dfd, _ in reversed(dir_fds):
                os.close(dfd)
        return
    from ctypes import wintypes
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
        wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL
    invalid = wintypes.HANDLE(-1).value
    handles = []
    seen_dirs = set()
    try:
        for p in paths:
            path_obj = Path(p)
            ancestors = [a for a in [path_obj.parent, *path_obj.parent.parents] if len(a.parts) > 1]
            for ancestor in reversed(ancestors):
                key = str(ancestor).lower()
                if key in seen_dirs:
                    continue
                seen_dirs.add(key)
                _reject_reparse_point(ancestor.parent, ancestor)
                dir_handle = k32.CreateFileW(str(ancestor), 0x00100001, 3, None, 3, 0x02200000, None)
                if not dir_handle or dir_handle == invalid:
                    raise ctypes.WinError(ctypes.get_last_error())
                handles.append(dir_handle)
            _reject_reparse_point(path_obj.parent, path_obj)
            handle = k32.CreateFileW(str(path_obj), 0x80000000, 1, None, 3, 0x00200000, None)
            if not handle or handle == invalid:
                raise ctypes.WinError(ctypes.get_last_error())
            handles.append(handle)
        yield {}
    finally:
        for handle in reversed(handles):
            k32.CloseHandle(handle)


def _open_xb_in_dir(path, dir_fds):
    if os.name == 'nt':
        return path.open('xb')
    dir_fd = dir_fds.get(path.parent)
    require(dir_fd is not None, 'pinned directory fd missing')
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, 'O_NOFOLLOW', 0) | getattr(os, 'O_CLOEXEC', 0)
    fd = os.open(path.name, flags, 0o666, dir_fd=dir_fd)
    try:
        return os.fdopen(fd, 'wb')
    except Exception:
        os.close(fd)
        raise


def _write_xb_pinned(path, data, root=None):
    check_root = root if root is not None else path.parent
    _reject_reparse_point(check_root, path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with _pin_directory(path.parent, root=check_root) as dir_fds:
        _reject_reparse_point(check_root, path)
        with _open_xb_in_dir(path, dir_fds) as stream:
            stream.write(data)


def publish(path, value, root=None):
    check_root = root if root is not None else path.parent
    _reject_reparse_point(check_root, path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with _pin_directory(path.parent, root=check_root) as dir_fds:
        _reject_reparse_point(check_root, path)
        tmp = path.with_name(f'.{path.name}.{os.getpid()}.tmp')
        _reject_reparse_point(check_root, tmp)
        if os.name != 'nt':
            dir_fd = dir_fds.get(path.parent)
            require(dir_fd is not None, 'pinned directory fd missing')
            try:
                os.unlink(tmp.name, dir_fd=dir_fd)
            except FileNotFoundError:
                pass
            with _open_xb_in_dir(tmp, dir_fds) as stream:
                stream.write((json.dumps(value, indent=2) + '\n').encode('utf-8'))
            os.replace(tmp.name, path.name, src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        else:
            if tmp.exists() or tmp.is_symlink():
                tmp.unlink()
            with tmp.open('xb') as stream:
                stream.write((json.dumps(value, indent=2) + '\n').encode('utf-8'))
            os.replace(tmp, path)


def _real_dir(st):
    return (stat.S_ISDIR(st.st_mode) and not stat.S_ISLNK(st.st_mode)
            and not getattr(st, 'st_file_attributes', 0) & 0x400)


def _reference_absent(state, ref):
    """True only with proof that nothing exists at an approved reference path.

    The first missing component must be a plain missing entry (on Windows ERROR_FILE_NOT_FOUND,
    never ERROR_PATH_NOT_FOUND). After the miss, every component above it must still be the same
    real directory (same device and file ID), and the missing component must still be missing.
    Anything else is not absent: a file of any kind (even unreadable or malformed), a directory
    or other entry at ref, a parent that is not a directory, a reparse point, a swap, or an error."""
    def lookup_missing(path):
        try:
            os.lstat(path)
        except FileNotFoundError as error:
            return getattr(error, 'winerror', None) in (None, 2)
        return False
    try:
        reject_reparse_ancestors(state, label='state')
        chain = [state]
        for part in ref.relative_to(state).parts:
            chain.append(chain[-1] / part)
        seen = []
        for current in chain:
            if lookup_missing(current):
                for above, before in zip(chain, seen):
                    again = os.lstat(above)
                    if not _real_dir(again) or (again.st_dev, again.st_ino) != (before.st_dev, before.st_ino):
                        return False
                return lookup_missing(current)
            st = os.lstat(current)
            if not _real_dir(st):
                return False
            seen.append(st)
    except (OSError, ValueError):
        return False
    return False


def _valid_preview_hold(plan):
    """A request carries no hold, or exactly the one the scanner writes: typed, preview planned, no pin."""
    return 'preview_hold' not in plan or (
        type(plan['preview_hold']) is str and plan['preview_hold'] == PREVIEW_REFERENCE_ABSENT
        and _valid_cases(plan.get('cases')) and 'preview' in plan['cases']
        and 'reference_sha256' not in plan)


def scan(state, repo, before, head):
    # An inherited Git trace target can write even during a read-only comparison.
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith('GIT_')}
    # Explicit zeroes also override destinations in system/global configuration.
    env.update(GIT_TRACE2='0', GIT_TRACE2_EVENT='0', GIT_TRACE2_PERF='0')

    def git(*args):
        return subprocess.check_output(['git', '-C', str(repo), *args], timeout=30, env=env,
                                       creationflags=_NO_WINDOW)
    require(re.fullmatch('[0-9a-f]{40}', head) and re.fullmatch('[0-9a-f]{40}', before), 'exact refs')
    git('merge-base', '--is-ancestor', before, head)
    paths = git('diff', '--no-renames', '--name-only', '-z', before, head).decode('utf8').split('\0')
    if before == head:
        return []
    for host in HOSTS:
        plan = plan_for(head, paths, host)
        path = state / head / host / '1/request.json'
        if plan['cases']:
            _reject_reparse_point(state, path)
            if path.exists():
                previous = _load_json_strict(_read_safe_text(state, path))
                require(set(plan['cases']) <= set(previous['cases']), 'broader plan needs new base directory')
                require(_valid_preview_hold(previous), 'invalid preview hold')
                ref = state / 'approved' / host / 'preview-reference.json'
                # Only a pinned request has a pin to compare. An unpinned one (held, or planned before
                # any approval) stays as planned when a reference is approved later: a new request
                # is needed, and replaying the same range must not stop the scanner.
                if ('preview' in previous.get('cases', []) and 'reference_sha256' in previous
                        and (ref.is_file() or ref.is_symlink())):
                    ref_bytes = _read_safe_bytes(state, ref)
                    ref_sha = hashlib.sha256(ref_bytes).hexdigest()
                    require(previous.get('reference_sha256') == ref_sha, 'changed approved preview reference pin')
                    copy = path.parent / ref.name
                    _reject_reparse_point(state, copy)
                    require(copy.is_file() and _read_verified(copy, ref_sha) == ref_bytes,
                            'changed approved preview reference copy')
            else:
                # A candidate cannot supply its own display hashes. Copy the independently
                # approved reference at planning time, before any worker is dispatched.
                ref = state / 'approved' / host / 'preview-reference.json'
                if 'preview' in plan['cases'] and (ref.is_file() or ref.is_symlink()):
                    ref_bytes = _read_safe_bytes(state, ref)
                    path.parent.mkdir(parents=True, exist_ok=True)
                    copy = path.parent / ref.name
                    _reject_reparse_point(state, copy)
                    if copy.exists():
                        if _read_safe_bytes(state, copy) != ref_bytes:
                            raise ValueError('existing reference target: ' + str(copy))
                    else:
                        _write_xb_pinned(copy, ref_bytes, root=state)
                    plan['reference_sha256'] = hashlib.sha256(ref_bytes).hexdigest()
                elif 'preview' in plan['cases'] and _reference_absent(state, ref):
                    plan['preview_hold'] = PREVIEW_REFERENCE_ABSENT
                publish(path, plan, root=state)
    return affected(paths)


def _valid_cases(cases):
    return (isinstance(cases, list) and bool(cases)
            and all(isinstance(c, str) for c in cases)
            and set(cases) <= {'mesh', 'export', 'preview'}
            and len(set(cases)) == len(cases))


def check_bench_admission(request, expected_hash, card, state=None):
    """A slot may open long after a retry was queued. Re-read raw history at launch."""
    request = Path(request)
    state_root = Path(state) if state is not None else (request.parents[3] if len(request.parents) >= 4 else None)
    require(state_root is not None, 'wrong bench request')
    _reject_reparse_point(state_root, request)
    data = _read_safe_bytes(state_root, request)
    require(hashlib.sha256(data).hexdigest() == expected_hash, 'bench request changed')
    plan = _load_json_strict(data)
    sha, host, attempt = plan['source'], plan['host'], plan['attempt']
    folder = request.parent
    require(request.name == 'request.json' and re.fullmatch('[0-9a-f]{40}', sha)
            and host in HOSTS and type(attempt) is int and attempt in (1, 2, 3)
            and _valid_cases(plan.get('cases'))
            and folder == state_root / sha / host / str(attempt) and _valid_preview_hold(plan)
            and card == f'GPU-BENCH-{sha[:12].upper()}-{host.upper()}-{attempt}', 'wrong bench request')
    for ordinal in range(1, attempt + 1):
        current = folder.parent / str(ordinal)
        req_path = current / 'request.json'
        ref_path = current / 'preview-reference.json'
        assessment = current / 'assessment.json'
        _reject_reparse_point(state_root, req_path)
        _reject_reparse_point(state_root, current / 'result.json')
        _reject_reparse_point(state_root, current / 'venue-baseline.json')
        prior = dict(plan, attempt=ordinal)
        require(_load_json_strict(_read_safe_text(state_root, req_path)) == prior, 'bench plan changed')
        if plan.get('reference_sha256'):
            _reject_reparse_point(state_root, ref_path)
            require(digest(ref_path) == plan['reference_sha256'],
                    'bench reference changed')
        expected = 'retry' if ordinal < attempt else 'pending'
        if assessment.exists() or assessment.is_symlink():
            require(_load_json_strict(_read_safe_text(state_root, assessment))['status'] == expected, 'bench assessment changed')
        require(decision(prior, current, read_only=True)[0] == expected, 'bench history requires reconciliation')


def prepare_retry(folder, plan, state=None):
    successor = folder.parent / str(plan['attempt'] + 1)
    if state is not None:
        _reject_reparse_point(state, successor)
    request = successor / 'request.json'
    following = dict(plan, attempt=plan['attempt'] + 1)
    queued = request.exists()
    if queued:
        require(_load_json_strict(_read_safe_text(state, request)) == following, 'different queued retry')
    if plan.get('reference_sha256'):
        ref = folder / 'preview-reference.json'
        # Hash the exact bytes transferred. Do not reopen a mutable source.
        data = _read_safe_bytes(state, ref)
        require(hashlib.sha256(data).hexdigest() == plan['reference_sha256'], 'changed retry reference')
        target = successor / ref.name
        _reject_reparse_point(state, target)
        if queued or target.exists():
            require(_read_safe_bytes(state, target) == data, 'changed queued reference')
        else:
            _write_xb_pinned(target, data, root=state)
    if not queued:
        publish(request, following, root=state)
    return successor, following, queued


def work(state):
    cards = []
    eligible_retries = set()
    held = set()
    for path in sorted(state.glob('*/*/*/request.json')):
        folder = path.parent
        try:
            _reject_reparse_point(state, path)
        except (OSError, ValueError):
            continue
        try:
            plan = _load_json_strict(_read_safe_text(state, path))
            sha, host, attempt = plan['source'], plan['host'], plan['attempt']
            require(re.fullmatch('[0-9a-f]{40}', sha) and host in HOSTS and _is_strict_int(attempt) and attempt in (1, 2, 3)
                    and folder == state / sha / host / str(attempt) and _valid_cases(plan.get('cases'))
                    and _valid_preview_hold(plan), 'bad queue record')
            # A queued retry can outlive the evidence that justified it. Reassess
            # all earlier attempts on this scan before handing out any new lease.
            if attempt > 1 and folder not in eligible_retries:
                publish(folder / 'assessment.json', dict(status='held', reason='predecessor no longer retryable'), root=state)
                continue
            status, reason = decision(plan, folder)
            if status == 'held':
                held.add(host)
            publish(folder / 'assessment.json', dict(status=status, reason=reason), root=state)
            if status in ('verified', 'held'):
                continue
            if status == 'retry':
                try:
                    successor, following, queued = prepare_retry(folder, plan, state=state)
                except (OSError, ValueError) as error:
                    status = 'repair'
                    publish(folder / 'assessment.json', dict(status=status, reason=str(error)[:200]), root=state)
                else:
                    eligible_retries.add(successor)
                    if queued:
                        continue
                    folder, plan, status = successor, following, 'pending'
            role = {'pending': 'BENCH', 'repair': 'REPAIR', 'escalate': 'REVIEW',
                    'reconcile': 'RECONCILE'}[status]
            card = f"GPU-{role}-{sha[:12].upper()}-{host.upper()}-{plan['attempt']}"
            if not (folder / (card + '.sent')).exists():
                cards.append(dict(card=card, kind='bench' if role == 'BENCH' else 'factory',
                                  plan=plan, folder=str(folder), role=role))
        except (OSError, ValueError, KeyError, TypeError) as error:
            try:
                publish(folder / 'assessment.json', dict(status='reconcile', reason=str(error)[:200]), root=state)
            except (OSError, ValueError):
                pass
            continue
    # One standing row per host records that its preview case is held, instead of a card per revision.
    # It is written once and never rewritten, so it holds no census that could go stale or under-list:
    # each held revision is the request whose assessment.json reads held. A row that cannot be created
    # fails the tick, so the scanner keeps its cursor and tries again.
    for host in sorted(held):
        row = state / 'held' / host / 'preview-reference-absent.json'
        _reject_reparse_point(state, row)
        if not (row.exists() or row.is_symlink()):
            row.parent.mkdir(parents=True, exist_ok=True)
            try:
                _write_xb_pinned(row, (json.dumps(dict(status='held', reason=PREVIEW_REFERENCE_ABSENT, host=host),
                                                  indent=2) + '\n').encode('utf-8'), root=state)
            except FileExistsError:
                pass  # Another scanner created the same fixed row first.
    return cards


def main():
    p = argparse.ArgumentParser()
    action = p.add_mutually_exclusive_group(required=True)
    action.add_argument('--state', type=Path)
    action.add_argument('--admit-bench', nargs=3, metavar=('REQUEST', 'SHA256', 'CARD'))
    action.add_argument('--bind', type=Path)
    action.add_argument('--capture-mesh', type=Path)
    p.add_argument('--harness', type=Path)
    p.add_argument('--oracle', type=Path)
    p.add_argument('--vectors', type=Path)
    p.add_argument('--exe', type=Path)
    p.add_argument('--dll', type=Path)
    p.add_argument('--archive-sha256')
    p.add_argument('--repo', type=Path, default=Path.cwd())
    p.add_argument('--admit-state', type=Path)
    p.add_argument('--base')
    p.add_argument('--head')
    args = p.parse_args()
    if args.admit_bench:
        request, expected_hash, card = args.admit_bench
        check_bench_admission(Path(request), expected_hash, card, state=args.admit_state)
        return
    if args.bind:
        if not (args.exe and args.dll and args.archive_sha256) or args.base is not None or args.head is not None:
            p.error('--bind requires --exe --dll --archive-sha256 and no scan options')
        bind(args.bind, args.exe, args.dll, args.archive_sha256, args.harness, args.oracle, args.vectors)
        return
    if args.capture_mesh:
        if not (args.dll and args.harness and args.oracle and args.vectors) or args.base is not None or args.head is not None:
            p.error('--capture-mesh requires --dll --harness --oracle --vectors and no scan options')
        capture_mesh(args.capture_mesh, args.dll, args.harness, args.oracle, args.vectors)
        return
    if args.state is None:
        p.error('--state is required for scan and work')
    if args.base is not None or args.head is not None:
        if not args.base or not args.head:
            p.error('--base and --head must be supplied together')
        scan(args.state, args.repo, args.base, args.head)
    print(json.dumps(work(args.state)))


if __name__ == '__main__':
    main()
