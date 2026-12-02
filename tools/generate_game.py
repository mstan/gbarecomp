#!/usr/bin/env python3
"""Generate a title's native sources in its build tree, from the original image."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tomllib


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--rom', type=Path, required=True)
    p.add_argument('--config', type=Path, action='append', required=True)
    p.add_argument('--producer', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--symbols', type=Path)
    p.add_argument('--data-symbols', type=Path)
    p.add_argument('--max-functions', type=int, default=65536)
    p.add_argument('--bios', action='store_true')
    a = p.parse_args()
    image = a.rom.resolve(strict=True)
    configs = [c.resolve(strict=True) for c in a.config]
    producer = a.producer.resolve(strict=True)
    out = a.out.resolve()
    cfg = tomllib.loads(configs[0].read_text(encoding='utf-8'))
    actual = hashlib.sha1(image.read_bytes()).hexdigest()
    expected = cfg.get('identity', {}).get('sha1') or cfg.get('rom', {}).get('sha1')
    if a.bios:
        expected = '300c20df6731a33952ded8c436f7f186d25d3492'
    if not expected:
        p.error('The game configuration must declare identity.sha1 or rom.sha1')
    if actual.lower() != expected.lower():
        p.error(f'Original image SHA-1 mismatch: expected {expected}, got {actual}')
    inputs = [producer, *configs]
    for value in (a.symbols, a.data_symbols):
        if value:
            inputs.append(value.resolve(strict=True))
    # Configured symbol/boundary files are inputs too; never depend on mtimes alone.
    def references(value, base):
        if isinstance(value, dict):
            for item in value.values():
                references(item, base)
        elif isinstance(value, list):
            for item in value:
                references(item, base)
        elif isinstance(value, str):
            candidate = base / value
            if candidate.suffix in ('.toml', '.tsv', '.json') and candidate.is_file():
                inputs.append(candidate.resolve())
    for config in configs:
        references(tomllib.loads(config.read_text(encoding='utf-8')), config.parent)
    identity = dict(image=actual, bios=a.bios, max_functions=a.max_functions,
                    inputs=[(str(f), hashlib.sha256(f.read_bytes()).hexdigest()) for f in inputs])
    stamp = out / 'generation.json'
    dispatch = out / ('bios_dispatch_table.cpp' if a.bios else 'dispatch_table.cpp')
    if stamp.is_file() and dispatch.is_file() and json.loads(stamp.read_text()) == identity:
        print(f'Native sources current: {out}')
        return
    out.mkdir(parents=True, exist_ok=True)
    command = [str(producer), '--bios' if a.bios else '--rom', str(image)]
    for config in configs:
        command += ['--config', str(config)]
    for value, flag in ((a.symbols, '--symbols'), (a.data_symbols, '--data-symbols')):
        if value:
            command += [flag, str(value.resolve(strict=True))]
    command += ['--out', str(out), '--max-functions', str(a.max_functions)]
    subprocess.run(command, cwd=configs[0].parent, check=True)
    stamp.write_text(json.dumps(identity, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
