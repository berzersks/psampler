"""Check release checksums, the C ABI and the already validated X012 smoke."""
import argparse
import csv
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
from tempfile import TemporaryDirectory
import wave

from build import ARTIFACTS, ROOT, sha

X012_SHA = '188bdf16078f169b2aaad43e2cc0fde74e7b25ff24031cba330dd54786907ca9'


def command(parts, **kwargs):
    return subprocess.check_output(parts, cwd=ROOT, text=True, **kwargs)


def abi(rebuild, work):
    library = rebuild / 'lib/libamd_native.a'
    definitions = command(['nm', '--extern-only', '--defined-only', library])
    declared = {name for path in (ROOT / 'include').glob('*.h')
                for name in re.findall(r'^\s*(?:uint32_t|unsigned|int|void|amd_batch\s*\*)\s*\b(amd_\w+)\s*\(',
                                       path.read_text(), re.M)}
    actual = {line.split()[-1] for line in definitions.splitlines() if re.search(r'\bT amd_', line)}
    if not declared or actual != declared:
        raise ValueError(f'ABI divergente: {sorted(actual ^ declared)}')
    undefined = command(['nm', '--undefined-only', library])
    if re.search(r'\b(?:OrtGetApiBase|dlopen|dlsym)\s*$', undefined, re.M):
        raise ValueError('O objeto nativo ganhou dependência de runtime externo.')
    logs = {}
    for name in ('abi_test', 'batch_abi_test'):
        obj = work / (name + '.o')
        target = work / name
        command(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Iinclude', '-c', f'tests/{name}.c', '-o', obj])
        command(['g++', '-static-libstdc++', '-static-libgcc', '-pthread', obj, library, '-o', target])
        logs[name] = command([target, '.', 'model/model.ort', '-']).strip()
    return sorted(actual), logs


def x012(rebuild, original, work):
    if sha(original) != X012_SHA:
        raise ValueError('O insumo do smoke deve ser o WAV X012 usado no recibo aprovado.')
    wav = work / 'X012.wav'
    shutil.copyfile(original, wav)
    with wave.open(str(wav), 'rb') as data:
        if (data.getnchannels(), data.getsampwidth(), data.getframerate()) != (1, 2, 8000):
            raise ValueError('Formato de referência divergente.')
        samples = data.readframes(80_000)
    example = subprocess.check_output([rebuild / 'bin/amd-example', '.', 'model/model.ort', '-'],
                                      cwd=ROOT, input=samples).decode().strip()
    standalone = [rebuild / 'bin/amd-wav', '.', 'model/model.ort', '-', '--batch', wav]
    tagged = [rebuild / 'bin/amd-wav-plc', *standalone[1:]]
    missing = subprocess.run(tagged, cwd=ROOT, capture_output=True, text=True)
    if missing.returncode == 0 or 'mapa PLC ausente' not in missing.stderr:
        raise ValueError('CLI não exigiu o mapa PLC.')
    wav.with_suffix('.wav.plc').touch(exist_ok=False)
    expected = {'label': '2', 'reason': '2', 'decision_samples': '12160'}
    result = {}
    for exe in (standalone, tagged):
        parsed, = csv.DictReader(io.StringIO(command(exe)))
        if any(parsed.get(k) != v for k, v in expected.items()):
            raise ValueError(f'Smoke X012 divergente: {exe[0].name}')
        result[exe[0].name] = {k: int(v) for k, v in expected.items()}
    if example != 'label=2 reason=2 samples=12160':
        raise ValueError('Saída divergente do exemplo C.')
    return dict(wav_sha256=X012_SHA, missing_plc_rejected=True, closes_machine_ms=1520,
                example=example, cli=result)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--artifacts', type=Path, default=ROOT)
    cli.add_argument('--smoke-wav', type=Path)
    args = cli.parse_args()
    rebuild = args.artifacts.resolve()
    subprocess.run(['sha256sum', '--check', '--strict', '--quiet', 'SHA256SUMS'], cwd=ROOT, check=True)
    assets = json.loads((ROOT / 'evidence/approved-assets.json').read_bytes())
    for name, checksum in assets.items():
        if sha(ROOT / name) != checksum:
            raise ValueError(f'Entrega congelada divergente: {name}')
    verified = {name: sha(rebuild / name) for name in ARTIFACTS}
    if any(verified[name] != assets[name] for name in ARTIFACTS):
        raise ValueError('Os artefatos recompilados divergem do candidato aprovado.')
    with TemporaryDirectory(prefix='amd-abi-') as d:
        work = Path(d)
        exports, smoke = abi(rebuild, work)
        result = dict(approved_artifacts=verified, licensed_package_hashes_ok=True,
                      toolchain_gcc=command(['gcc', '--version']).splitlines()[0],
                      abi_c_test=smoke, c_exports=exports,
                      x012=x012(rebuild, args.smoke_wav, work) if args.smoke_wav else None)
        print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
