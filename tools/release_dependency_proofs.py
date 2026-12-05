"""Locate complete constants and byte-identical upstream distribution members.

The catalog contains hashes derived from the named upstream source tables,
never from a cartridge. Each match must reproduce the complete table. Padding
proofs either join two complete constants or name one exact reviewed binary.
Only a complete member identity from a pinned public distribution archive can
prove an entire binary. Names, sections and observed ROM ranges do not qualify.
"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re


def read_catalogs():
    constants = json.loads(Path(__file__).with_name('release_dependency_constants.json').read_text())
    distributions = json.loads(Path(__file__).with_name('release_dependency_proofs.json').read_text())
    return constants, distributions


def dependency_proof_entries(catalogs=None):
    """Named prospective proofs, including those unused by the current package."""
    constants, distributions = catalogs if catalogs is not None else read_catalogs()
    entries = []
    for table in constants['tables']:
        entries.append(dict(proof_id='dependency-table:'+table['id'],
            classification='complete independently sourced dependency constant',
            source=table['source'], sha256=table['sha256'], bytes=table['bytes']))
        if table.get('reviewed_zero_prefix'):
            entries.append(dict(proof_id='dependency-zero-prefix:'+table['id'],
                classification='complete dependency constant and exact-binary zero alignment',
                source=table['source'], **table['reviewed_zero_prefix']))
    for pair in constants.get('padding_pairs', []):
        entries.append(dict(proof_id='dependency-padding:'+pair['before']+'+'+pair['after'],
            classification='complete independent dependency constants and bounded zero alignment',
            **pair))
    for binary in distributions['distribution_binaries']:
        entries.append(dict(binary, proof_id='upstream-binary:'+binary['id'],
            classification='upstream distribution binary'))
    return entries


def unused_proof_entries(regions, catalogs=None):
    used = {region['proof_id'] for region in regions if 'proof_id' in region}
    return [entry for entry in dependency_proof_entries(catalogs)
            if entry['proof_id'] not in used]


def dependency_source_ranges(blob):
    catalog, distributions = read_catalogs()
    if len(blob) < 6:
        return []
    if blob[:2] != b'MZ' and not (blob[:4] == b'\x7fELF' and blob[5] == 1):
        return []  # The reviewed encodings are little-endian.
    found, regions = {}, []
    binary_hash = None
    for table in catalog['tables']:
        prefix = bytes.fromhex(table['prefix_hex'])
        size = table['bytes']
        at = blob.find(prefix)
        while at >= 0:
            if at + size <= len(blob) and hashlib.sha256(blob[at:at + size]).hexdigest() == table['sha256']:
                region = dict(table, offset=at, proof_id='dependency-table:'+table['id'],
                    classification='complete independently sourced dependency constant')
                region.pop('prefix_hex')
                regions.append(region)
                found.setdefault(table['id'], []).append(region)
                padding = table.get('reviewed_zero_prefix')
                if padding:
                    if binary_hash is None:
                        binary_hash = hashlib.sha256(blob).hexdigest()
                    count = padding['bytes']
                    if (binary_hash == padding['binary_sha256'] and at >= count and
                            blob[at - count:at] == bytes(count)):
                        regions.append(dict(region, offset=at-count, bytes=size+count,
                            proof_id='dependency-zero-prefix:'+table['id'],
                            classification='complete dependency constant and exact-binary zero alignment',
                            padding_bytes=count))
            at = blob.find(prefix, at + 1)
    for pair in catalog.get('padding_pairs', []):
        for before in found.get(pair['before'], []):
            end = before['offset'] + before['bytes']
            for after in found.get(pair['after'], []):
                gap = after['offset'] - end
                if 0 <= gap <= pair['max_zero_bytes'] and blob[end:after['offset']] == bytes(gap):
                    regions.append(dict(offset=before['offset'], bytes=after['offset']+after['bytes']-before['offset'],
                        proof_id='dependency-padding:'+pair['before']+'+'+pair['after'],
                        classification='complete independent dependency constants and bounded zero alignment',
                        before=before['id'], after=after['id'], padding_bytes=gap,
                        source_proofs=[before['source'], after['source']]))
    # A complete file identical to a fixed public archive member cannot contain
    # player-input bytes added by this build. The checked-in archive URL/hash,
    # member/hash and licence permit reproduction without any game inputs.
    # All locally built or changed binaries retain only complete-table proofs.
    for dependency in distributions['distribution_binaries']:
        archive = dependency['archive']
        if (not all(re.fullmatch(r'[0-9a-f]{64}', value)
                    for value in (dependency['sha256'], archive['sha256'], archive['member_sha256']))
                or dependency['sha256'] != archive['member_sha256']
                or not archive['url'].startswith('https://') or not archive['member']
                or not dependency['license'] or dependency['bytes'] < 6):
            raise ValueError('Incomplete upstream distribution identity: '+dependency['id'])
        if binary_hash is None:
            binary_hash = hashlib.sha256(blob).hexdigest()
        if binary_hash != dependency['sha256'] or len(blob) != dependency['bytes']:
            continue
        regions.append(dict(dependency, offset=0, proof_id='upstream-binary:'+dependency['id'],
            classification='upstream distribution binary',
            runtime_use='exact upstream member identity; individual field semantics not inferred'))
    return sorted(regions, key=lambda value: value['offset'])
