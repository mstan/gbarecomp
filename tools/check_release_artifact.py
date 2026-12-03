#!/usr/bin/env python3
"""Check final GBA binaries for original-image data and build-machine paths.

Artifact inspection only: no build, runtime launch or historical release scan.
Instruction masks come from the exact emitted instruction comments; original
RAM guard bytes qualify only where that same generated body decoded them.
"""
from __future__ import annotations

# Generic content/PE/path classification adapted from mstan/nesrecomp:
# tools/check_embedded_data.py, Git blob 264be190e9063d155ea942e821f8551ec9ec4cfd.
# https://github.com/mstan/nesrecomp/blob/master/tools/check_embedded_data.py
# Keep the compiled-code/data distinction; no whole-image/function exemption.
import argparse
import hashlib
from itertools import islice
import json
import mmap
from pathlib import Path
import re
import subprocess
import sys

from require_release import read_cache

WINDOW = 16
# Independently derived masks used by ordinary bitstream/math algorithms.
# Only exact 16-byte windows qualify, including unaligned partial words.
_U32_BIT_MASK_SEQUENCE = b''.join(((1 << bits) - 1).to_bytes(4, 'little') for bits in range(33))
_U32_BIT_MASK_WINDOWS = frozenset(_U32_BIT_MASK_SEQUENCE[index:index + WINDOW]
    for index in range(len(_U32_BIT_MASK_SEQUENCE) - WINDOW + 1))
_SIGNED_SQUARE_DELTAS = bytes((n * n if n < 8 else -(16 - n) ** 2) & 255
                             for n in range(16))
# Pin the reviewed permissive source, never original-image bytes. A dependency
# edit must receive a new source review before it can supply table proofs.
_REVIEWED_IMGUI_SOURCE_SHA256 = '98043978cc3102ac03f1f1997865a89fa0b2e0466896271653f8f3443626f5ce'

def linear(run: bytes) -> bool:
    if len(run) < 3:
        return True
    step = (run[1] - run[0]) & 0xFF
    return all(((run[i + 1] - run[i]) & 0xFF) == step for i in range(len(run) - 1))


def two_pieces(run: bytes) -> bool:
    """At most two arithmetic pieces: zero fill then a counting sequence, etc."""
    return linear(run) or any(linear(run[:s]) and linear(run[s:]) for s in range(1, len(run)))


def bit_transitions(window: bytes) -> int:
    """Changes between neighbouring bits, read least significant bit first
    (the order of a per-byte bitset such as the generated PRG_CODE_BYTES)."""
    bits = int.from_bytes(window, 'little')
    return bin((bits ^ (bits >> 1)) & ((1 << (len(window) * 8 - 1)) - 1)).count('1')


def trivial(window: bytes) -> bool:
    if window in _U32_BIT_MASK_WINDOWS or window == _SIGNED_SQUARE_DELTAS:
        return True
    if len(set(window)) <= 3 or max(window.count(b) for b in set(window)) * 4 >= len(window) * 3:
        return True
    if two_pieces(window):
        return True
    # Two interleaved counting sequences (16-bit counters, pairs of a counter
    # and a constant): compression tables and font data hold these.
    if two_pieces(window[0::2]) and two_pieces(window[1::2]):
        return True
    # Four interleaved counting sequences (32-bit counters, each value repeated
    # four times as in zlib's length and distance tables).
    if all(linear(window[k::4]) for k in range(4)):
        return True
    # A bit mask with at most four bit edges (a few solid runs of set and
    # clear bits): bitsets of code positions and integer constants such as
    # 1, -2 or $3FFFFFFFFF read this way, and so does a solid graphics fill.
    return bit_transitions(window) <= 4


def independent_source_arrays(cache):
    """Literal integer tables from the pinned permissive UI dependency.

    Read committed Git blobs, not arbitrary local data or original images.
    A complete table must occur in a binary before any of its windows qualify.
    Array names and binary symbols grant no exemption.
    """
    ui_value = cache.get('GBARECOMP_RUNTIME_UI_ROOT') or cache.get('RECOMP_UI_ROOT')
    if not ui_value:
        return []
    ui, title = Path(ui_value).resolve(), Path(cache['CMAKE_HOME_DIRECTORY']).resolve()

    def git(root, *args):
        return subprocess.check_output(['git', *args], cwd=root)

    pin = git(title, 'ls-tree', 'HEAD', 'recomp-ui').split()
    if len(pin) != 4 or pin[0] != b'160000':
        raise ValueError('Independent UI constants require a recorded title gitlink')
    revision = git(ui, 'rev-parse', 'HEAD').decode('ascii').strip()
    if revision != pin[2].decode('ascii'):
        raise ValueError('Independent UI constants must use the title-pinned revision')
    if git(ui, 'status', '--porcelain', '--untracked-files=all', '--ignore-submodules=none').strip():
        raise ValueError('Independent UI constants require clean source')
    source = 'src/third_party/imgui/imgui_draw.cpp'
    raw = git(ui, 'show', revision + ':' + source)
    source_hash = hashlib.sha256(raw).hexdigest()
    if source_hash != _REVIEWED_IMGUI_SOURCE_SHA256:
        raise ValueError('Independent UI integer-table source changed; review its constants before packaging')
    license_source = 'src/third_party/imgui/LICENSE.txt'
    license_blob = git(ui, 'show', revision + ':' + license_source)
    if not license_blob.startswith(b'The MIT License (MIT)'):
        raise ValueError('Independent UI table license requires review')
    text, arrays = raw.decode('utf-8'), []
    declaration = r'static\s+const\s+short\s+\w+\s*\[\s*\]\s*=\s*\{(.*?)\};'
    for match in re.finditer(declaration, text, re.S):
        body = re.sub(r'/\*.*?\*/|//[^\n]*', '', match[1], flags=re.S)
        decimal = r'[+-]?(?:0|[1-9][0-9]*)'
        if not re.fullmatch(r'\s*(?:' + decimal + r'\s*,\s*)*' + decimal + r'\s*,?\s*', body):
            continue  # Expressions/macros and other literal bases are not inferred.
        values = [int(value.strip()) for value in body.split(',') if value.strip()]
        if len(values) * 2 < WINDOW or any(not -32768 <= value <= 32767 for value in values):
            continue
        arrays.append(dict(values=values, source='recomp-ui/' + source,
            source_commit=revision, source_sha256=source_hash,
            source_line=text[:match.start()].count('\n') + 1,
            license='MIT', license_source='recomp-ui/' + license_source,
            license_sha256=hashlib.sha256(license_blob).hexdigest()))
    return arrays


def independent_source_ranges(blob, arrays):
    """Only exact complete source tables, at their actual binary locations."""
    if len(blob) < 6:
        return []
    if blob[:2] == b'MZ' or blob[:4] == b'\x7fELF' and blob[5] == 1:
        order = 'little'
    elif blob[:4] == b'\x7fELF' and blob[5] == 2:
        order = 'big'
    else:
        return []
    regions = []
    for array in arrays:
        data = b''.join(value.to_bytes(2, order, signed=True) for value in array['values'])
        at = blob.find(data)
        while at >= 0:
            proof = {key: value for key, value in array.items() if key != 'values'}
            regions.append(dict(proof, offset=at, bytes=len(data), byte_order=order,
                classification='independent permissive-source integer table'))
            at = blob.find(data, at + 1)
    return sorted(regions, key=lambda region: region['offset'])


def independent_source_window(at, regions):
    return any(region['offset'] <= at and at + WINDOW <= region['offset'] + region['bytes']
               for region in regions)


def pe_relocation_bytes(blob: bytes) -> set[int]:
    """File offsets of validated PE base-relocation pointers, else no exclusions.

    Do not infer pointers from their values alone: require the relocation
    directory, a supported relocation type, and a mapped in-image target.
    """
    def uint(at: int, size: int) -> int:
        if at < 0 or at + size > len(blob):
            raise ValueError('truncated PE field')
        return int.from_bytes(blob[at:at + size], 'little')

    try:
        if blob[:2] != b'MZ':
            return set()
        pe = uint(0x3C, 4)
        if pe < 0x40 or blob[pe:pe + 4] != b'PE\0\0':
            return set()
        count, opt_size = uint(pe + 6, 2), uint(pe + 20, 2)
        opt = pe + 24
        table = opt + opt_size
        if not count or table + count * 40 > len(blob):
            return set()
        magic = uint(opt, 2)
        if magic == 0x10B:
            width, kind, dirs, base_at = 4, 3, 96, 28
        elif magic == 0x20B:
            width, kind, dirs, base_at = 8, 10, 112, 24
        else:
            return set()
        if opt_size < dirs:
            return set()
        directory_count = uint(opt + dirs - 4, 4)
        if directory_count <= 5 or dirs + directory_count * 8 > opt_size:
            return set()
        image_base, image_size = uint(opt + base_at, width), uint(opt + 56, 4)
        headers = uint(opt + 60, 4)
        if (not image_size or image_base + image_size > 1 << (width * 8) or
                not table + count * 40 <= headers <= len(blob)):
            return set()
        # Keep both virtual and raw ranges unambiguous. A zero-filled virtual
        # tail may be a pointer target, but a relocation slot must be on disk.
        sections: list[tuple[int, int, int, int]] = []
        for i in range(count):
            at = table + i * 40
            virtual, rva = uint(at + 8, 4), uint(at + 12, 4)
            size, raw = uint(at + 16, 4), uint(at + 20, 4)
            span = max(virtual, size)
            if (not span or rva < headers or rva + span > image_size or
                    (size and (raw < headers or raw + size > len(blob)))):
                return set()
            for old_rva, old_span, old_raw, old_size in sections:
                if (rva < old_rva + old_span and old_rva < rva + span or
                        size and old_size and raw < old_raw + old_size and old_raw < raw + size):
                    return set()
            sections.append((rva, span, raw, size))

        def file_offset(rva: int, size: int) -> int:
            for start, _, raw, raw_size in sections:
                if start <= rva and rva + size <= start + raw_size:
                    return raw + rva - start
            raise ValueError('PE RVA is not fully file-backed')

        reloc_rva, reloc_size = uint(opt + dirs + 5 * 8, 4), uint(opt + dirs + 5 * 8 + 4, 4)
        if not reloc_rva or not reloc_size:
            return set()
        cursor = file_offset(reloc_rva, reloc_size)
        end = cursor + reloc_size
        relocated: set[int] = set()
        while cursor < end:
            if cursor + 8 > end:
                return set()
            page, block_size = uint(cursor, 4), uint(cursor + 4, 4)
            if page & 0xFFF or block_size < 8 or block_size % 4 or cursor + block_size > end:
                return set()
            for at in range(cursor + 8, cursor + block_size, 2):
                entry = uint(at, 2)
                if entry >> 12 == 0:  # IMAGE_REL_BASED_ABSOLUTE padding
                    continue
                if entry >> 12 != kind:
                    return set()
                slot = file_offset(page + (entry & 0xFFF), width)
                target = uint(slot, width) - image_base
                if not (0 <= target < headers or
                        any(rva <= target < rva + span for rva, span, _, _ in sections)):
                    return set()
                relocated.update(range(slot, slot + width))
            cursor += block_size
        return relocated
    except ValueError:
        return set()


def path_hits(blob: bytes, paths: list[Path]) -> list[str]:
    hits = []
    for path in paths:
        for form in {str(path), str(path).replace('\\', '/'), str(path).replace('/', '\\')}:
            needle = form.lower()
            if len(needle) < 8:
                if len(needle) < 3 or needle.rstrip('/\\').endswith(':'):
                    continue
                needle = needle.rstrip('/\\') + ('\\' if '\\' in needle else '/')
            if (re.search(re.escape(needle.encode('utf-8', 'replace')), blob, re.I) or
                    re.search(re.escape(needle.encode('utf-16-le', 'replace')), blob, re.I)):
                hits.append(form)
    return sorted(set(hits))


INSTRUCTION = re.compile(r'^\s*/\* ([0-9A-F]{8})\s+[0-9a-f]{8} ([AT]) ')
FUNCTION = re.compile(r'^void (\w+)\(void\) \{')
COPY = re.compile(r'^/\* Byte-verified ROM copy from 0x([0-9A-F]{8}) \*/')
GUARD = re.compile(r'^const uint8_t ram_bytes_(\d+)\[\] = \{([\d,u]*)\};$')
TEMPLATE = re.compile(r'^(.*?)ram_aot_(\d+)(?:_cart)?$')
OTHER_PATH = re.compile(rb'(?i)(?:[FG]:[\\/](?:Temp|Projects)[\\/]|C:[\\/]Users[\\/])[\x20-\x7e]{3,160}')
OTHER_PATH16 = re.compile(rb'(?i)(?:[FG]\x00:\x00[\\/]\x00|C\x00:\x00[\\/]\x00U\x00s\x00e\x00r\x00s\x00[\\/]\x00)(?:[\x20-\x7e]\x00){3,160}')


def marked_runs(marked):
    """Every contiguous marked range, without a per-byte report or truncation."""
    start = None
    for index, value in enumerate(marked):
        if value and start is None:
            start = index
        if start is not None and (not value or index + 1 == len(marked)):
            end = index if not value else index + 1
            yield start, end
            start = None


def runs(data, marked):
    for start, end in marked_runs(marked):
        yield data[start:end]


def instruction_evidence(build, generated, parts):
    """Use emitted instruction sites, never function/dependency bounding ranges."""
    import tomllib
    guards, covered, origins = {}, {}, {}
    copies = set()
    source_files = set()
    validated = set()
    for directory in generated:
        for stamp in directory.rglob('*generation.json'):
            record = json.loads(stamp.read_text(encoding='utf-8'))
            identity = record.get('identity', record)
            expected = identity.get('image') or identity.get('original')
            part_number = 1 if identity.get('bios') else 0
            if expected and (part_number >= len(parts) or expected != parts[part_number]['sha1']):
                raise ValueError('Generated corpus does not match the original cartridge')
            if expected:
                validated.add(part_number)
            for name, _ in identity.get('inputs', []):
                if Path(name).suffix == '.toml':
                    source_files.add(Path(name))
        for dispatch in directory.rglob('*dispatch_table.cpp'):
            prefix = dispatch.name[:-len('dispatch_table.cpp')]
            for line in dispatch.open(encoding='utf-8'):
                match = GUARD.match(line.rstrip())
                if match:
                    key = (dispatch.parent, prefix, int(match[1]))
                    values = [int(value.removesuffix('u')) for value in match[2].split(',') if value]
                    guards[key] = bytes(values)
                    covered[key] = bytearray(len(values))
    if 0 not in validated:
        raise ValueError('Generated corpus lacks a verified original-image identity; regenerate through the shared recipe')
    for source in source_files:
        config = tomllib.loads(source.read_text(encoding='utf-8'))
        for copy in config.get('code_copy', []):
            copies.add((int(copy['runtime_start']), int(copy['source_start']), int(copy['size'])))

    sites = 0
    for directory in generated:
        for shard in directory.rglob('*recompiled*.cpp'):
            if not shard.resolve().is_relative_to(build):
                raise ValueError('Generated source must stay inside the build tree')
            original_corpus = bool(re.fullmatch(r'recompiled_\d+\.cpp', shard.name))
            bios_corpus = shard.name == 'bios_recompiled.cpp'
            pending_source = None
            current = None
            canonical = None
            for line in shard.open(encoding='utf-8'):
                if match := COPY.match(line):
                    pending_source = int(match[1], 16)
                if match := FUNCTION.match(line):
                    template = TEMPLATE.fullmatch(match[1])
                    current = (shard.parent, template[1], int(template[2])) if template else None
                    canonical = None
                    if current is not None:
                        if current not in guards:
                            raise ValueError('Generated RAM body has no corresponding byte guard')
                        if pending_source is not None:
                            origins[current] = pending_source
                        if current not in origins:
                            raise ValueError('Generated RAM body has no ROM source mapping')
                    pending_source = None
                match = INSTRUCTION.match(line)
                if not match:
                    continue
                pc, width = int(match[1], 16), 2 if match[2] == 'T' else 4
                sites += 1
                if current is not None:
                    if canonical is None:
                        canonical = pc
                    offset = pc - canonical
                    raw = guards[current]
                    if offset < 0 or offset + width > len(raw):
                        raise ValueError('Generated RAM instruction exceeds its byte guard')
                    covered[current][offset:offset + width] = b'\x01' * width
                    # Only actual original bytes gain original-image positions.
                    # Initialized/prefixed variants contribute their own exact
                    # compiled guard bytes below, never a blanket ROM allowance.
                    origin = origins[current] - 0x08000000 + offset
                    image = parts[0]['data']
                    if 0 <= origin <= len(image) - width and image[origin:origin + width] == raw[offset:offset + width]:
                        parts[0]['code'][origin:origin + width] = b'\x01' * width
                elif bios_corpus and len(parts) > 1 and pc + width <= len(parts[1]['data']):
                    if 1 not in validated:
                        raise ValueError('BIOS instruction evidence lacks its generated input identity')
                    parts[1]['code'][pc:pc + width] = b'\x01' * width
                elif original_corpus:
                    sources = {source + pc - address for address, source, size in copies
                               if address <= pc and pc + width <= address + size}
                    if len(sources) > 1:
                        continue  # Ambiguous copies are explained by their exact RAM views.
                    source = next(iter(sources)) if sources else pc
                    offset = source - 0x08000000
                    if 0 <= offset <= len(parts[0]['data']) - width:
                        parts[0]['code'][offset:offset + width] = b'\x01' * width
    if not sites:
        raise ValueError('No emitted instruction evidence found; refusing a content exemption')
    content = set()
    def add(run):
        content.update(run[index:index + WINDOW] for index in range(len(run) - WINDOW + 1))
    for part in parts:
        for run in runs(part['data'], part['code']):
            add(run)
    pad = bytes(WINDOW - 1)
    for key, raw in guards.items():
        if not any(covered[key]):
            raise ValueError('Generated RAM guard has no translated instruction evidence')
        for run in runs(raw, covered[key]):
            add(pad + run + pad)
    return content, sites


def classify_binary(blob, parts, content, fingerprints, source_ranges=()):
    """NES classification with a compact candidate index; all matches verified.

    Hashes only select candidates. Exact original bytes and validated PE slots
    decide every finding, so fingerprint collisions grant no exemption.
    """
    relocated = pe_relocation_bytes(blob)
    seen = set()
    explained = [bytearray(len(part['data'])) for part in parts]
    bad = [bytearray(len(part['data'])) for part in parts]
    for at in range(len(blob) - WINDOW + 1):
        window = blob[at:at + WINDOW]
        if hash(window) not in fingerprints or window in seen:
            continue
        if independent_source_window(at, source_ranges):
            # Do not add this window to seen: identical bytes outside a proved
            # source-table occurrence still require ordinary classification.
            continue
        if any(index in relocated for index in range(at, at + WINDOW)):
            continue  # Another occurrence outside pointer slots must still count.
        if trivial(window):
            seen.add(window)
            continue
        positions = []
        for number, part in enumerate(parts):
            offset = part['data'].find(window)
            while offset >= 0:
                positions.append((number, offset))
                offset = part['data'].find(window, offset + 1)
        if not positions:
            continue
        seen.add(window)
        for number, offset in positions:
            code = parts[number]['code']
            if window in content or (WINDOW - sum(code[offset:offset + WINDOW])) * 2 < WINDOW:
                for index in range(offset, offset + WINDOW):
                    if code[index] or window in content:
                        explained[number][index] = 1
            else:
                for index in range(offset, offset + WINDOW):
                    if not code[index]:
                        bad[number][index] = 1
    report = []
    for part, good, wrong in zip(parts, explained, bad):
        findings = bytearray(value and not good[index] for index, value in enumerate(wrong))
        report.append(dict(input=part['name'], sha1=part['sha1'], bytes=len(part['data']),
            code_positions=sum(part['code']), code_bytes_found=sum(good), data_bytes_found=sum(findings),
            first_data_offsets=list(islice((index for index, value in enumerate(findings) if value), 16)),
            unexplained_runs=[dict(offset=start, bytes=end-start,
                classification='original bytes without translated-instruction evidence',
                runtime_use='not established by static artifact inspection')
                for start, end in marked_runs(findings)]))
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--generated-dir', type=Path, action='append',
                        help='Actual generated corpus root; repeat for additional roots')
    parser.add_argument('--rom', type=Path, help='Default: recorded GBARECOMP_ROM')
    parser.add_argument('--bios', type=Path, help='Default: recorded GBARECOMP_BIOS when present')
    parser.add_argument('--exe', type=Path, action='append', default=[])
    parser.add_argument('--stage-dir', type=Path, help='Inspect every PE/ELF binary in this package tree')
    parser.add_argument('--owned', type=Path, action='append', default=[],
                        help='Engine-built binaries; unexplained machine paths also fail these')
    parser.add_argument('--json', type=Path, help='Private report outside the packaged tree')
    args = parser.parse_args()
    try:
        build = args.build_dir.resolve()
        cache = read_cache(build)
        source_arrays = independent_source_arrays(cache)
        rom = (args.rom or Path(cache['GBARECOMP_ROM'])).resolve(strict=True)
        bios = args.bios or (Path(cache['GBARECOMP_BIOS']) if cache.get('GBARECOMP_BIOS') else None)
        parts = []
        for name, path in [('cartridge', rom), *([('BIOS', bios.resolve(strict=True))] if bios else [])]:
            data = path.read_bytes()
            parts.append(dict(name=name, data=data, code=bytearray(len(data)), sha1=hashlib.sha1(data).hexdigest()))
        generated = [directory.resolve() for directory in (args.generated_dir or [build/'generated'])]
        bios_generated = cache.get('GBARECOMP_GENERATED_BIOS_DIR')
        if bios_generated and not any(Path(bios_generated).resolve().is_relative_to(directory) for directory in generated):
            generated.append(Path(bios_generated).resolve())
        if any(not directory.is_relative_to(build) or not directory.is_dir() for directory in generated):
            raise ValueError('Generated corpus roots must exist inside the recorded build tree')
        content, sites = instruction_evidence(build, generated, parts)
        fingerprints = {hash(part['data'][index:index + WINDOW]) for part in parts
                        for index in range(len(part['data']) - WINDOW + 1)}
        binaries = {path.resolve() for path in args.exe}
        stage = args.stage_dir.resolve() if args.stage_dir else None
        if stage:
            if args.json and args.json.resolve().is_relative_to(stage):
                raise ValueError('Artifact evidence must stay outside the packaged tree')
            for path in stage.rglob('*'):
                if path.is_file():
                    with path.open('rb') as stream:
                        header = stream.read(4)
                    if header.startswith(b'MZ') or header == b'\x7fELF':
                        binaries.add(path.resolve())
        if not binaries:
            raise ValueError('Supply --exe or a package --stage-dir containing binaries')
        owned = {path.resolve() for path in args.owned} or {path.resolve() for path in args.exe}
        paths = [rom, rom.parent, build]
        if bios:
            paths += [bios.resolve(), bios.resolve().parent]
        for key in ('CMAKE_HOME_DIRECTORY', 'GBARECOMP_ROOT', 'RECOMP_UI_ROOT', 'GBARECOMP_RUNTIME_UI_ROOT',
                    'ARM_RECOMP_CORE_DIR', 'RECOMP_SHARED_CORE_ROOT'):
            if cache.get(key):
                paths.append(Path(cache[key]))
        for key in ('GBARECOMP_ROM', 'GBARECOMP_BIOS'):
            if cache.get(key):
                recorded = Path(cache[key])
                paths += [recorded, recorded.parent]
        output = []
        failed = False
        for binary in sorted(binaries):
            with binary.open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as blob:
                source_ranges = independent_source_ranges(blob, source_arrays)
                report = classify_binary(blob, parts, content, fingerprints, source_ranges)
                hits = path_hits(blob, paths)
                other = sorted({match.group().decode('ascii', 'replace') for match in OTHER_PATH.finditer(blob)})
                other += sorted({match.group().decode('utf-16-le', 'replace') for match in OTHER_PATH16.finditer(blob)})
                name = binary.relative_to(stage).as_posix() if stage and binary.is_relative_to(stage) else binary.name
                result = dict(binary=name, sha256=hashlib.sha256(blob).hexdigest(), inputs=report,
                              build_paths=hits, other_machine_paths=other,
                              engine_built=binary in owned,
                              independent_source_ranges=source_ranges)
                output.append(result)
                failed |= bool(hits) or any(row['data_bytes_found'] for row in report) or (binary in owned and bool(other))
                print(name, 'original-data-bytes='+str(sum(row['data_bytes_found'] for row in report)),
                      'build-paths='+str(len(hits)), 'other-paths='+str(len(other)), flush=True)
        if args.json:
            args.json.parent.mkdir(parents=True, exist_ok=True)
            args.json.write_text(json.dumps(dict(window=WINDOW, instruction_sites=sites, binaries=output), indent=2)+'\n', encoding='utf-8')
        if failed:
            print('FAIL: original data or build-machine paths require review', file=sys.stderr)
            return 1
        print('PASS: no unexplained original-image data or own build paths; artifact inspection only')
        return 0
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    sys.exit(main())
