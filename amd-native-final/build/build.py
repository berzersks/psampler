"""Compile the frozen sources with the reference toolchain and compare artifacts."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
ARTIFACTS = ('bin/amd-wav', 'bin/amd-wav-plc', 'bin/amd-example', 'lib/libamd_native.a')


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def command_line(cmd):
    return subprocess.check_output(cmd, text=True).splitlines()[0]


def build(destination):
    recipe = json.loads((ROOT / 'build/core-recipe.json').read_bytes())
    backend = json.loads((ROOT / 'build/backend-recipe.json').read_bytes())
    expected = json.loads((ROOT / 'evidence/approved-assets.json').read_bytes())
    actual_toolchain = {
        'compiler': command_line(['g++', '-dumpfullversion']),
        'binutils': command_line(['ar', '--version']),
        'libc': command_line(['getconf', 'GNU_LIBC_VERSION']),
    }
    for key, value in actual_toolchain.items():
        if value != recipe[key]:
            raise ValueError(f'Toolchain divergente para {key}: {value}; esperado {recipe[key]}')

    with TemporaryDirectory(prefix='amd-frozen-') as scratch:
        work = Path(scratch)
        overlay, objects, products = (work / name for name in ('overlay', 'objects', 'products'))
        objects.mkdir()
        products.mkdir()
        bindings = {'/lab/': ROOT / 'src/frozen', '/overlay/': overlay,
                    '/build/': objects, '/out/': products, '/package/': ROOT}

        def move_path(part):
            for prefix, target in bindings.items():
                if part.startswith(prefix):
                    return str(target / part[len(prefix):])
            if part.startswith('/'):
                raise ValueError(f'Caminho não declarado no recipe: {part}')
            return part

        def call(args):
            options = [('-I' + move_path(x[2:]) if x.startswith('-I/') else move_path(x)) for x in args]
            subprocess.run(options, cwd=objects, check=True)

        for internal, checksum in {**recipe['source_sha256'], **backend['source_sha256']}.items():
            original = ROOT / 'src/overlay' / internal[len('/overlay/'):] if internal.startswith('/overlay/') else Path(move_path(internal))
            if sha(original) != checksum:
                raise ValueError(f'Fonte congelado divergente: {internal}')
        shutil.copytree(ROOT / 'src/overlay', overlay)
        # The stored header preserves its original bytes. Only its include location
        # is resolved in the private working copy, using the identical bundled header.
        generated = overlay / 'screening.hpp'
        source = generated.read_text()
        original = '#include "/lab/research/operational_calibration/terminal-and-plc/build/matcher/normalization/bounded_front.hpp"'
        if source.count(original) != 1:
            raise ValueError('Include congelado divergente.')
        current = move_path(original.removeprefix('#include "').removesuffix('"'))
        generated.write_text(source.replace(original, '#include "' + current + '"'))
        for cmd in backend['commands']:
            call(cmd)
        for member, checksum in backend['object_sha256'].items():
            if sha(objects / member) != checksum:
                raise ValueError(f'Objeto congelado divergente: {member}')
        for cmd in recipe['core_commands']:
            call(cmd)
        call(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-I/package/include', '-c',
              '/package/examples/example.c', '-o', '/build/example.o'])
        call(['g++', '-static-libstdc++', '-static-libgcc', '-pthread', '/build/example.o',
              '/out/libamd_native.a', '-o', '/out/amd-example'])

        actual = {name: sha(products / Path(name).name) for name in ARTIFACTS}
        for name, digest in actual.items():
            if digest != expected[name]:
                raise ValueError(f'Binário divergente: {name} ({digest})')
        for name in ARTIFACTS:
            target = destination / name
            target.parent.mkdir(parents=True, exist_ok=True)
            with (products / Path(name).name).open('rb') as src, target.open('xb') as dst:
                shutil.copyfileobj(src, dst)
            target.chmod(0o755 if name.startswith('bin/') else 0o644)
        print(json.dumps(dict(toolchain=actual_toolchain, artifacts=actual, objects=backend['object_sha256']),
                         ensure_ascii=False, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    if not args.destination.is_dir() or any(args.destination.iterdir()):
        parser.error('Informe um diretório de saída vazio e previamente criado.')
    build(args.destination.resolve())
