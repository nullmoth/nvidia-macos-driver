#!/usr/bin/env python3
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

repo = Path(__file__).resolve().parents[1]
probe_source = repo / 'tools/nvk_vram_pressure_probe.c'
cases = [
    ('refusal', '0', 120, 'spill off: allocation past free VRAM is refused with VK_ERROR_OUT_OF_DEVICE_MEMORY'),
    ('reclaim', '0', 120, 'spill off: freed VRAM is allocatable again while GPU work is still in flight'),
    ('spill', '1', 240, 'spill on: allocations pass the VRAM heap and GPU copies through spilled memory are exact'),
]

parser = argparse.ArgumentParser(
    description='Fill the GPU memory through a built NVK renderer and check refusal, reclaim and spill. '
                'Uses the whole VRAM heap for a few minutes: run it on an otherwise idle desktop.')
parser.add_argument('--runtime', type=Path, required=True,
                    help='runtime directory with lib/libnvk_renderer.dylib (for example the Minecraft runtime)')
parser.add_argument('--baseline-runtime', type=Path,
                    help='optional runtime without the reclaim retry, expected to fail the reclaim case')
parser.add_argument('--headers', type=Path, default=os.environ.get('VULKAN_HEADERS'),
                    help='Vulkan-Headers include directory (default: $VULKAN_HEADERS)')
parser.add_argument('--cases', default=','.join(name for name, *_ in cases),
                    help='comma-separated subset of refusal,reclaim,spill')
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()

selected = args.cases.split(',')
unknown = sorted(set(selected) - {name for name, *_ in cases})
if unknown:
    parser.error(f'unknown case: {", ".join(unknown)}')
if not args.headers or not (Path(args.headers) / 'vulkan/vulkan_core.h').is_file():
    parser.error('--headers (or $VULKAN_HEADERS) must name a directory containing vulkan/vulkan_core.h')
runtimes = [('candidate', args.runtime)]
if args.baseline_runtime:
    runtimes.insert(0, ('baseline', args.baseline_runtime))
for _, runtime in runtimes:
    if not (runtime / 'lib/libnvk_renderer.dylib').is_file():
        parser.error(f'{runtime} has no lib/libnvk_renderer.dylib')

args.output = args.output.resolve()
args.output.mkdir(parents=True, exist_ok=False)
probe = args.output / 'nvk-vram-pressure-probe'
build = ['xcrun', 'clang', '-arch', 'x86_64', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
         '-I', str(Path(args.headers).resolve()), str(probe_source), '-o', str(probe)]
built = subprocess.run(build, capture_output=True, text=True)
if built.returncode:
    sys.exit(f'probe does not build:\n{built.stdout}{built.stderr}')


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def summary(text):
    keep = re.compile(r'^(vram type|allocated|PASS|FAIL|RESULT)')
    return [line for line in text.splitlines() if keep.match(line)]


rows = []
failed = False
for label, runtime in runtimes:
    library = (runtime / 'lib/libnvk_renderer.dylib').resolve()
    for name, spill, timeout, expectation in cases:
        if name not in selected or (label == 'baseline' and name != 'reclaim'):
            continue
        env = dict(os.environ, NVK_VRAM_SPILL=spill)
        log = args.output / f'{label}-{name}.log'
        with log.open('w') as handle:
            try:
                process = subprocess.run([str(probe), str(library), name], env=env, stdout=handle,
                                         stderr=subprocess.STDOUT, timeout=timeout)
                status = process.returncode
            except subprocess.TimeoutExpired:
                status = 'timeout'
        text = log.read_text(errors='replace')
        passed = status == 0 and f'RESULT {name} PASS' in text
        if label == 'baseline':
            ok = status == 1 and f'RESULT {name} FAIL' in text
            expected = 'reclaim failure reproduced without the retry'
        else:
            ok = passed
            expected = expectation
        failed |= not ok
        rows.append({'runtime': label, 'case': name, 'result': 'PASS' if ok else 'FAIL', 'exit': status,
                     'NVK_VRAM_SPILL': spill, 'expected': expected, 'renderer_sha256': sha256(library),
                     'lines': summary(text), 'log': log.name})
        print(f'{label} {name}: {"PASS" if ok else "FAIL"} (exit {status})', flush=True)
        for line in summary(text):
            print(f'    {line}', flush=True)
        time.sleep(2)

(args.output / 'RESULTS.json').write_text(json.dumps({
    'probe_source': 'tools/nvk_vram_pressure_probe.c',
    'probe_source_sha256': sha256(probe_source),
    'build': build,
    'checks': rows,
}, indent=2) + '\n')
sys.exit(1 if failed else 0)
