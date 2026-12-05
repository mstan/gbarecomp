"""Locate complete, reviewed dependency constants without exempting a binary.

The catalog contains hashes derived from the named upstream source tables,
never from a cartridge. Each match must reproduce the complete table. Padding
proofs either join two complete constants or name one exact reviewed binary.
"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path


def dependency_source_ranges(blob):
    catalog = json.loads(Path(__file__).with_name('release_dependency_constants.json').read_text())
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
                region = dict(table, offset=at, classification='complete independently sourced dependency constant')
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
                        classification='complete independent dependency constants and bounded zero alignment',
                        before=before['id'], after=after['id'], padding_bytes=gap,
                        source_proofs=[before['source'], after['source']]))
    # These are fixed, reviewed package identities, not a DLL-name exclusion.
    # Installation/archive receipts establish independent distribution provenance;
    # they do not claim to identify each field's semantics or freshly verify
    # a package signature. Every other physical occurrence stays unproved.
    for dependency in catalog.get('distribution_occurrences', []):
        if binary_hash is None:
            binary_hash = hashlib.sha256(blob).hexdigest()
        if binary_hash != dependency['binary_sha256']:
            continue
        for occurrence in dependency['ranges']:
            at, size = occurrence['offset'], occurrence['bytes']
            if (0 <= at and size >= 16 and at + size <= len(blob) and
                    hashlib.sha256(blob[at:at+size]).hexdigest() == occurrence['sha256']):
                regions.append(dict(occurrence, binary_sha256=binary_hash,
                    distribution_receipt=dependency['package'],
                    classification='independently packaged dependency bytes',
                    runtime_use='individual field semantics not inferred'))
    return sorted(regions, key=lambda value: value['offset'])
