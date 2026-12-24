"""Run on a booked Windows host against a private, stamped release and the tracked clip."""
import argparse
import json
import os
import re
import shutil
import subprocess
import time
from pathlib import Path

if __package__:
    from .gpu_export_check import CLIP_HASH as CLIP, check_tags, digest, read_tags_and_digest, require, saved_curve_check
else:
    from gpu_export_check import CLIP_HASH as CLIP, check_tags, digest, read_tags_and_digest, require, saved_curve_check
HERE = Path(__file__).resolve().parent
_NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0) if os.name == 'nt' else 0


def recipe_for(mode, mean):
    recipe = (HERE / 'gpu-look.marxml').read_text(encoding='utf-8')
    if mean:
        recipe = recipe.replace('<dualIsoInterpolation>0', '<dualIsoInterpolation>1')
    if mode in ('fresh', 'resume'):
        recipe = recipe.replace('15:40:5650:5', '15:70:6150:10')
    if mode == 'off':
        recipe = recipe.replace('<lookAssistEnabled>1', '<lookAssistEnabled>0')
    if mode in ('sampled', 'invalid'):
        recipe = recipe.replace('0:10:5200:0;15:40:5650:5', '' if mode == 'sampled' else 'invalid')
    return recipe


def trial(app, env, root, case, mode, codec, mean, gpu, source, expected_dll_sha=None, expected_exe_sha=None):
    arm = 'cuda' if gpu else 'cpu'
    name = f'{case}-{mode}-{arm}'
    output = root / name
    if mode == 'resume':
        shutil.copytree(root / f'{case}-saved-{arm}', output)
    profile = root / (name + '.json')
    log = root / (name + '.log')
    sidecar = root / (name + '.marxml')
    sidecar.write_text(recipe_for(mode, mean), encoding='utf-8')
    run_env = dict(env, MLVAPP_EXPORT_STAGE_PROFILE_FILE=str(profile),
                   MLVAPP_CRASH_FORENSICS_LOG_DIR=str(root / 'logs' / name))
    if expected_exe_sha:
        require(digest(app) == expected_exe_sha, 'bound executable changed before launch')
    if gpu:
        dll_path = app.with_name('igpu_recon_cuda.dll')
        if expected_dll_sha:
            require(digest(dll_path) == expected_dll_sha, 'bound CUDA DLL changed before launch')
        run_env.update(MLVAPP_GPU_EXPORT='1', MLVAPP_GPU_EXPORT_TRUSTED='1',
                       MLVAPP_GPU_EXPORT_BACKEND='cuda',
                       MLVAPP_GPU_EXPORT_DLL=str(dll_path),
                       MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256=expected_dll_sha or digest(dll_path))
    start = time.perf_counter()
    with (root / (name + '.txt')).open('wb') as out:
        subprocess.run([str(app), '--batch', '--input', str(root / 'input.MLV'),
                        '--output', str(output), '--receipt', str(sidecar), '--max-frames', '16',
                        '--cdng-codec', codec, '--log', str(log), '--verbose'] +
                       (['--resume'] if mode == 'resume' else []), cwd=app.parent, env=run_env,
                       timeout=480, check=True, stdout=out, stderr=subprocess.STDOUT,
                       creationflags=_NO_WINDOW)
    elapsed = time.perf_counter() - start
    text = log.read_text(encoding='utf-8')
    require('DONE input exported=16 skipped=0' in text, 'partial export ' + name)
    require(re.search(r'(?:^|\s)disoAveraging=' + str(int(mean)) + r'(?:\s|$)', text) is not None, 'wrong interpolation')
    metadata = '\n'.join(p.read_text(encoding='utf-8') for p in (root / 'logs' / name).glob('*.log'))
    match = re.search(r'"build_sha"\s*:\s*"([a-f0-9]{40})"', metadata)
    require(match and match[1] == source, 'wrong executable stamp')
    levels = (output / 'input/input.rawlevels').read_text().splitlines()[0]
    require((' la=1' in levels) == (mode != 'off'), 'Look Assist state')
    if mode in ('saved', 'resume', 'fresh'):
        require('source=saved keyframes=2 dynamic=true' in text and ' dyn=' in levels,
                'saved curve ignored')
    if mode in ('sampled', 'invalid'):
        require('source=sampled' in text and 'source=saved' not in text, 'bad curve fallback')
    p = json.loads(profile.read_text())
    require(p['frame_count'] == len(p['frames']) == 16, 'incomplete profile')
    for i, row in enumerate(p['frames']):
        require(row['success'] and type(row['frame_index']) is int and row['frame_index'] == i
                and type(row['gpu_export_rc']) is int and row['gpu_export_rc'] == 0
                and all(row['gpu_export_' + key] == gpu for key in ('attempted', 'replaced', 'trusted')),
                f'{name} backend frame {i}')
    files = sorted((output / 'input').glob('*.dng'))
    require(len(files) == 16, 'missing DNG')
    expected_comp = 1 if codec == 'uncompressed' else 7
    parsed = [read_tags_and_digest(f, expected_compression=expected_comp, expected_width=1808, expected_height=2268, expected_bps=16) for f in files]
    hashes = [h for _, h in parsed]
    tags = []
    if mode in ('saved', 'resume', 'fresh'):
        tags = [t for t, _ in parsed]
        check_tags(tags, mode)
    return dict(name=name, seconds=elapsed, profile=digest(profile), sidecar=digest(sidecar),
                hashes=hashes, levels=levels, tags=tags, log=digest(log))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exe', required=True, type=Path)
    ap.add_argument('--source', required=True)
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--clip', type=Path, default=HERE.parents[1] / 'tests/fixtures/clips/large_dual_iso.mlv')
    ap.add_argument('--cpu-only', action='store_true', help='local diagnostic, never GPU evidence')
    ap.add_argument('--attempt', type=int, default=1, choices=(1, 2, 3))
    args = ap.parse_args()
    app, root = args.exe.resolve(), args.out.resolve()
    require(re.fullmatch('[0-9a-f]{40}', args.source), 'full source SHA required')
    require(digest(args.clip) == CLIP, 'requires tracked fixture')
    clip_bytes = args.clip.stat().st_size
    arms = 1 if args.cpu_only else 2
    projected_output_bytes = arms * 9 * 16 * (1808 * 2268 * 2 + 65536) + 64 * 1024**2
    require(shutil.disk_usage(root.parent).free >= 20 * 1024**3 + clip_bytes + projected_output_bytes, 'projected disk floor')
    require((app.parent / 'platforms/qwindows.dll').is_file(), 'missing Windows platform plugin')
    root.mkdir()
    staged_clip = root / 'input.MLV'
    shutil.copyfile(args.clip, staged_clip)
    require(digest(staged_clip) == CLIP, 'staged clip digest mismatch')
    env = {k: v for k, v in os.environ.items() if not k.startswith(('MLVAPP_', 'QT_'))}
    env.update(QT_OPENGL='desktop', QT_QPA_PLATFORM='windows', QT_PLUGIN_PATH=str(app.parent),
               QT_QPA_PLATFORM_PLUGIN_PATH=str(app.parent / 'platforms'),
               PATH=r'C:\Qt\6.10.2\mingw_64\bin;C:\Qt\Tools\mingw1310_64\bin;' +
               str(app.parent) + ';' + env['PATH'], TEMP=str(root), TMP=str(root),
               MLVAPP_AUTOMATION_SETTINGS_DIR=str(root / 'settings'),
               MLVAPP_CRASH_FORENSICS_LOG_DIR=str(root / 'logs'),
               MLVAPP_EXPORT_STAGE_PROFILER='1', MLVAPP_EXPORT_STAGE_PROFILE_BUILD_ID=args.source)
    rows = []
    identity = dict(source=args.source, exe=digest(app), clip=CLIP, host=os.environ['COMPUTERNAME'].upper(),
                    dll=None if args.cpu_only else digest(app.with_name('igpu_recon_cuda.dll')))
    if args.attempt is not None:
        identity['attempt'] = args.attempt
    for mean in (False, True):
        for codec in ('lossless', 'uncompressed'):
            case = ('mean-' if mean else 'amaze-') + codec
            modes = ['saved']
            if not mean and codec == 'lossless':
                modes += ['resume', 'fresh', 'sampled', 'invalid', 'off']
            cases = {}
            for j, mode in enumerate(modes):
                order = [False] if args.cpu_only else [bool(j % 2), not bool(j % 2)]
                pair = []
                for gpu in order:
                    row = trial(app, env, root, case, mode, codec, mean, gpu, args.source, identity['dll'], identity['exe'])
                    require(digest(app) == identity['exe'], 'bound executable changed after launch')
                    if gpu:
                        require(digest(app.with_name('igpu_recon_cuda.dll')) == identity['dll'],
                                'bound CUDA DLL changed after launch')
                    print(row['name'], round(row['seconds'], 3), flush=True)
                    rows.append(row)
                    pair.append((row['hashes'], row['levels']))
                require(pair[0] == pair[-1], 'CPU and CUDA differ ' + case + mode)
                cases[mode] = pair[0][0]
            if 'resume' in cases:
                saved_curve_check(cases['saved'], cases['resume'], cases['fresh'])
                require(cases['invalid'] == cases['sampled'], 'invalid curve recovery')
                require(cases['off'] != cases['saved'], 'bypass did not change output')
    name = 'cpu-diagnostic.json' if args.cpu_only else 'matrix.json'
    (root / name).write_text(json.dumps(dict(identity=identity, rows=rows), indent=2))
    require(digest(app) == identity['exe'], 'bound executable changed during run')


if __name__ == '__main__':
    main()
