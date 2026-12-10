"""Build the memory-backed psampler archive from the verified AMD package."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
from tempfile import TemporaryDirectory


SOURCE = Path(__file__).resolve().parent
SCREENING_INCLUDE = 'research/operational_calibration/terminal-and-plc/build/matcher/normalization/bounded_front.hpp'
ASSETS = (
    'experiments/discriminative/open-context-v2-runs/fold-0-regression.txt',
    'experiments/discriminative/open-context-v2-runs/fold-0-vocabulary.txt',
    'experiments/discriminative/open-hybrid-runs/fold-0-hybrid-cuts.txt',
    'model/model.ort.decoder.bin',
    'model/model.ort.encoder.bin',
    'model/model.ort.stft.bin',
    'reports/offline-compact/fold-0/model/cuts.txt',
    'reports/offline-compact/fold-0/model/kws-acoustic.txt',
    'reports/offline-compact/fold-0/model/model.txt',
    'reports/offline-compact/fold-0/model/templates-noisy.bin',
    'reports/offline-compact/fold-0/model/templates.bin',
    'reports/offline-ctc-fusion/fold-0/profile-ctc.txt',
    'reports/offline-ctc-v2/fold-0/model.txt',
)


def write_assets(package: Path, work: Path) -> None:
    manifest = dict(line.split(maxsplit=1)[::-1]
                    for line in (package / 'SHA256SUMS').read_text().splitlines())
    assembly = ['.section .rodata']
    declarations = []
    entries = []
    for index, name in enumerate(ASSETS):
        payload = (package / name).read_bytes()
        if hashlib.sha256(payload).hexdigest() != manifest[name]:
            raise ValueError(f'Embedded AMD asset failed verification: {name}')
        size = len(payload)
        symbol = f'psampler_amd_asset_{index}'
        path = work / f'{symbol}.bin'
        path.write_bytes(payload)
        assembly.extend(('.balign 16', f'.globl {symbol}', f'.hidden {symbol}',
                         f'.type {symbol}, @object', f'{symbol}:',
                         f'.incbin {json.dumps(str(path))}', f'.size {symbol}, .-{symbol}'))
        declarations.append(f'extern const char {symbol}[{size}];')
        entries.append(f'    {{"{name}", std::string_view({symbol}, {size})}},')
    assembly.append('.section .note.GNU-stack,"",@progbits')
    (work / 'embedded_data.S').write_text('\n'.join(assembly) + '\n')
    (work / 'embedded_data.hpp').write_text('\n'.join((
        '#pragma once', '#include <string_view>', 'extern "C" {', *declarations, '}',
        'namespace psampler_amd {',
        'struct Asset { std::string_view name, bytes; };',
        'inline constexpr Asset embedded_assets[] = {', *entries, '};', '}', '',
    )))


def recipe_arg(arg: str, roots: dict[str, Path]) -> str:
    flag, path = ('-I', arg[2:]) if arg.startswith('-I') else ('', arg)
    for prefix, directory in roots.items():
        if path.startswith(prefix):
            return flag + str(directory / path[len(prefix):])
    return arg


def build(package: Path, output: Path, cc: list[str], cxx: list[str], ar: list[str]) -> None:
    backend = json.loads((package / 'build/backend-recipe.json').read_text())
    target = subprocess.check_output([*cxx, '-dumpmachine'], text=True).strip()
    musl = '-linux-musl' in target
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix='build-', dir=output.parent) as scratch:
        work = Path(scratch)
        frozen = work / 'frozen'
        overlay = work / 'overlay'
        shutil.copytree(package / 'src/frozen', frozen)
        subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', str(SOURCE / 'loaders.patch')],
                       cwd=frozen, check=True)
        write_assets(package, work)

        commands = backend['commands']
        if musl:
            shutil.copytree(package / 'src/overlay', overlay)
            screening = overlay / 'screening.hpp'
            source = screening.read_text()
            include = f'#include "/lab/{SCREENING_INCLUDE}"'
            if source.count(include) != 1:
                raise ValueError('Unexpected include in the approved screening header')
            screening.write_text(source.replace(include, f'#include "{frozen / SCREENING_INCLUDE}"'))
            core = json.loads((package / 'build/core-recipe.json').read_text())
            commands = [core['core_commands'][0], *commands]

        roots = {'/lab/': frozen, '/overlay/': overlay, '/build/': work}
        for _, *args in commands:
            options = [recipe_arg(arg, roots) for arg in args]
            subprocess.run([*cxx, '-DPSAMPLER_AMD_EMBEDDED', '-I', str(SOURCE), '-I', str(work), *options],
                           cwd=work, check=True)

        if not musl:
            with (work / 'core.o').open('wb') as core:
                subprocess.run([*ar, 'p', str(package / 'lib/libamd_native.a'), 'core.o'],
                               stdout=core, check=True)
        subprocess.run([*cc, '-c', 'embedded_data.S', '-o', 'embedded_data.o'], cwd=work, check=True)
        subprocess.run([*ar, 'rcsD', output.name, 'core.o', 'silero.o', 'phonetic.o', 'embedded_data.o'],
                       cwd=work, check=True)
        os.replace(work / output.name, output)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('package', type=Path)
    parser.add_argument('archive', type=Path)
    parser.add_argument('--cc', required=True, type=shlex.split)
    parser.add_argument('--cxx', required=True, type=shlex.split)
    parser.add_argument('--ar', required=True, type=shlex.split)
    args = parser.parse_args()
    build(args.package.resolve(), args.archive.resolve(), args.cc, args.cxx, args.ar)
