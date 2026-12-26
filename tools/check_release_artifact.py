#!/usr/bin/env python3
"""Check final GBA binaries for original-image data and build-machine paths.

Artifact inspection only: no build, runtime launch or historical release scan.
Instruction masks describe decoded original-input positions only. They never
prove how a matching physical occurrence in the final binary is used.
"""
from __future__ import annotations

# Generic content/PE/path classification adapted from RetroPortingToolKit/nesrecomp:
# tools/check_embedded_data.py, Git blob 264be190e9063d155ea942e821f8551ec9ec4cfd.
# https://github.com/RetroPortingToolKit/nesrecomp/blob/master/tools/check_embedded_data.py
# Keep the compiled-code/data distinction; no whole-image/function exemption.
import argparse
import ast
import hashlib
from itertools import islice
import json
import mmap
from pathlib import Path
import re
import subprocess
import sys
import tomllib

from require_release import read_cache
from release_dependency_proofs import dependency_proof_entries, dependency_source_ranges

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
_REVIEWED_STB_WRITE_SOURCE_SHA256 = 'cbd5f0ad7a9cf4468affb36354a1d2338034f2c12473cf1a8e32053cb6914a05'
_REVIEWED_STB_IMAGE_SOURCE_SHA256 = '866095d4107665b4f2ac84e5aa25c7b4bd2f89c5408348c87fdec8891661cace'
_REVIEWED_TINYFD_SOURCE_SHA256 = '08a6f1e82c2dc88e90e21f279ccf75c96ad6ae860e60f5cdbc7c6e0419e35e54'
# Four complete Windows dialog literals, including their UTF-16 terminators.
# These are reviewed source locations and payloads, never matching ROM text.
_REVIEWED_TINYFD_LITERALS = (
    ('tinyfd_notifyPopupW_hta_template', 1302, 978,
     '4284cfa996485849d6efc5ee6f742a14ebc07b3a1d384223b68a6f6dbdb8e4d6'),
    ('tinyfd_inputBoxW_quote_guard', 1392, 140,
     '319e914cce3e312c38e15e0192754a3996510422bcb2b9f67d1a5606c975ac4d'),
    ('tinyfd_inputBoxW_hta_template', 1451, 908,
     '6b0575f3fb4c187f5b17f28dd10797769cafb894cb219abf606f089fcc5a4128'),
    ('tinyfd_inputBoxW_vbscript_handlers', 1476, 908,
     '2c89b6fb7434746eb923fc5edcfa79c8f8dda4a7adc637d19b51b34dcc7b98d2'),
)
# Complete reviewed UI literals, including their C terminators. Source hashes,
# exact lines and payload hashes bound this list; arbitrary UI text does not
# supply proofs. Adjacent C literals form one complete UTF-8 payload.
_REVIEWED_LAUNCHER_IMGUI_SOURCE_SHA256 = '80ca8382c74315f283e13700be372a6bc19522712a4a89c15241eb5613ca3528'
_REVIEWED_UI_UTF8_SOURCES = (
    ('src/common/backends/imgui/launcher_imgui.cpp',
     _REVIEWED_LAUNCHER_IMGUI_SOURCE_SHA256, 'LICENSE',
     '676252c9efb0849cc08cdba279318b4d62ae144c19a52a0aa7ab5ca845ae5ddc', (
        ('launcher_package_installed', 13613, 54,
         '13ae6e06db25c4b8d5356c800a6d03b5c9173453d3b7acb92bd478cc3db89c95'),
        ('launcher_automatch_declined', 9254, 69,
         '0302496a1451e0642ca222708f8dd2d405a27d0535f1b920b73ee085012c6a48'),
        ('launcher_netplay_mode_help', 12761, 75,
         'e14423e8aed821ec49e7322ffd852b065e4492160af454e905dd57633f890023'),
        ('launcher_lobby_pick_mods', 11676, 46,
         '0b66c6ba54cbb9b319b2d5677fe51766355f53a656e8693bc2c3bc505c3510f8'),
        ('launcher_bios_selection_remove', 6065, 70,
         '5345b5099212a2565e767dadcd9d500fa9ff946b33ac0851fef452b3a4b3c314'),
        ('launcher_disc_prepare_help', 15945, 203,
         '7afdebadea75e4bf78c3bdba414c8357f49ca32f74ea7cdba096f2b922c10c0e'),
        ('launcher_lobby_mods_heading', 11285, 11,
         '1b1b526425311c4bf6573c83f41b3ec433745d38a5aa8ac7036b1a2a59fa2a46'),
        ('launcher_lobby_mods_help', 11293, 52,
         'b089364d679d4a6b31477a521f2e25d8f7a959b363ac59891a9225c31c789fd1'),
        ('launcher_settings_saved', 6362, 61,
         'cbb0acc5c7c7bf6e7ba6f0de9c2f9036eb91157bffd324791fc65c4055ca2dfb'),
        ('launcher_retail_bios_prepare_openbios', 16153, 231,
         'e75df37326ded821eba92285be7a8e3c1c41c38c6b8cbc52876ca6f2af164dc9'),
        ('launcher_retail_bios_prepare', 16159, 167,
         '96a1db8cf768627f324da2888c9825e182df168d91d20df695b5030dd94dd1f4'),
        ('launcher_run_ahead_help', 2198, 249,
         '50770785e3ca4d949baf9158fd480fbeccaac85df8aecef3de6dd805e70ffd13'),
        ('launcher_track_image_extension', 15908, 5,
         '19cbd0732b4d0d958b63df246c78f22d205148e02788ca616f31a9b85e382db7', 1),
        ('launcher_track_image_help', 15911, 118,
         '5b547d0d0cb59f25ef81987aa3b14f9a77a3af00659e8e638e6186c161e3c75a'),
        ('launcher_online_unavailable', 12805, 44,
         'c1d5b74b38eb4421efd703405e9f5465460255533b376cc4ea2d45651535f865'),
        ('launcher_room_chat_unavailable', 12079, 36,
         'fccd1214485dbd370e105516d4fa57d7cb2cf8dad65d6c0e1779d58f1c4977fb', 1),
        ('launcher_server_chat_unavailable', 12100, 40,
         'b11ec26af88fd48ce6a2d7783aed4c965e0ca8271a45ec5070215b5edb3fd6b4'),
    )),
    ('src/common/launcher_model.c',
     '8c053975e34b1b60623a318ffcd7ee0587cc7277a6af0ee695d08165d0e726ae',
     'LICENSE',
     '676252c9efb0849cc08cdba279318b4d62ae144c19a52a0aa7ab5ca845ae5ddc', (
        ('launcher_file_open_failed', 1835, 66,
         'be38cf8a3d6fa029943d97e72b9fdcba9cc3b13dc2e81f3df15a3d7f81854f5b'),
        ('launcher_host_relay_spectators', 5995, 88,
         'bb50e007e8a29642c70eb2751050566aea363e00d5be3378d2e6aad47353382c'),
    )),
    ('src/third_party/imgui/imgui.cpp',
     '53c75988381cb52158ea6704d3e3060647258e9ed389780fb1f58b17bea14500',
     'src/third_party/imgui/LICENSE.txt',
     '55e058cc5899e6077a819ad1005d6d1f4528f65ae100795c9692f9fa6525a8ce', (
        ('imgui_debug_break_tooltip', 16085, 122,
         '4c1442f71a2b8eb7c07850381c29b65377f5ff5479a80e2472b1d6a7aa2140cd'),
        ('imgui_debug_break_warning', 15570, 133,
         'cd86813d0a4c67dceaf9185438cfb93d9cbebcf766523cf1e6139338ae367b79'),
    )),
    ('src/common/backends/imgui/card_manager_imgui.hpp',
     '49c8dcb9f875a64834969a326626f92a0659d3df68a035ffc2c808fb8c2693c3',
     'LICENSE', '676252c9efb0849cc08cdba279318b4d62ae144c19a52a0aa7ab5ca845ae5ddc', (
        ('launcher_card_empty_save_help', 142, 48,
         '76892f97aa99e1e51a568237871415c9fe1908161d51e60af534ef79d6c151df'),
    )),
    ('src/common/recomp_runtime_settings.c',
     'bd79693fc53a06da69433190efd9f1ccb802988279010ae78433c2d6d98ce5ab',
     'LICENSE', '676252c9efb0849cc08cdba279318b4d62ae144c19a52a0aa7ab5ca845ae5ddc', (
        ('launcher_resume_game_help', 164, 39,
         'db5c35cf6563c35b8e3f01243a5ff17a8fe12a690a7fe914366310a637731205'),
    )),
    ('src/common/recomp_moderation.c',
     'a327fb1a4d3c28425c44703d83546ec3cafcfe45889a0458d4da56c4c30b28f2',
     'LICENSE', '676252c9efb0849cc08cdba279318b4d62ae144c19a52a0aa7ab5ca845ae5ddc', (
        ('launcher_moderation_file_help', 92, 562,
         'fdf238d028d2ca2dbffe9f4f983941cef3ae26b71ce439ae0da7c7156e45d07c'),
    )),
    ('src/common/launcher_directory_url.h',
     '4b81c412ab69036a062a320f02ec9cf4770b48ada49a23607a7b3ffae178e0f9',
     'LICENSE', '676252c9efb0849cc08cdba279318b4d62ae144c19a52a0aa7ab5ca845ae5ddc', (
        ('hex_uppercase', 31, 17,
         '15035c2b8a71a2cf05f146d7e149a0d0399298833e1394702fbaf2aaa822c08e'),
    )),
    ('src/common/sha1.c',
     '3a611143e2944cc52413d25ec7cebd75e1dc49a877a3e836f2f27ee05c02fcee',
     'LICENSE', '676252c9efb0849cc08cdba279318b4d62ae144c19a52a0aa7ab5ca845ae5ddc', (
        ('hex_lowercase', 57, 17,
         '70ca616894848c45de4e2792711f36c998413e0eab1c6621fe9761118b8fd51a'),
    )),
)
_HEX_LITERAL_PAYLOADS = dict(hex_lowercase=b'0123456789abcdef\0',
                             hex_uppercase=b'0123456789ABCDEF\0')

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
    """Reviewed complete constants from the pinned permissive UI dependency.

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

    source = 'src/third_party/stb_image_write.h'
    raw = git(ui, 'show', revision + ':' + source)
    source_hash = hashlib.sha256(raw).hexdigest()
    if source_hash != _REVIEWED_STB_WRITE_SOURCE_SHA256:
        raise ValueError('Independent UI JPEG-table source changed; review its constants before packaging')
    text = raw.decode('utf-8')
    license_at = text.find('ALTERNATIVE A - MIT License')
    if license_at < 0 or 'Permission is hereby granted, free of charge' not in text[license_at:]:
        raise ValueError('Independent UI JPEG-table license requires review')
    # Only these two reviewed declarations supply byte-array proofs. Other
    # constants in this header, or similarly named binary symbols, do not.
    for name, size in (('std_ac_chrominance_values', 162),
                       ('std_ac_chrominance_nrcodes', 17),
                       ('std_dc_chrominance_values', 12),
                       ('std_dc_chrominance_nrcodes', 17),
                       ('std_ac_luminance_values', 162),
                       ('std_ac_luminance_nrcodes', 17),
                       ('std_dc_luminance_values', 12),
                       ('std_dc_luminance_nrcodes', 17)):
        declaration = (r'static\s+const\s+unsigned\s+char\s+' + name +
                       r'\s*\[\s*\]\s*=\s*\{(.*?)\};')
        matches = list(re.finditer(declaration, text, re.S))
        if len(matches) != 1:
            raise ValueError('Reviewed UI JPEG table declaration is missing or ambiguous')
        match = matches[0]
        body = re.sub(r'/\*.*?\*/|//[^\n]*', '', match[1], flags=re.S)
        literal = r'(?:0[xX][0-9a-fA-F]+|0|[1-9][0-9]*)'
        if not re.fullmatch(r'\s*(?:' + literal + r'\s*,\s*)*' + literal + r'\s*,?\s*', body):
            raise ValueError('Reviewed UI JPEG table must contain literal bytes')
        values = [int(value.strip(), 0) for value in body.split(',') if value.strip()]
        if len(values) != size or any(not 0 <= value <= 255 for value in values):
            raise ValueError('Reviewed UI JPEG table size or byte range changed')
        arrays.append(dict(values=values, element_bytes=1, signed=False, table=name,
            source='recomp-ui/' + source, source_commit=revision,
            source_sha256=source_hash, source_line=text[:match.start()].count('\n') + 1,
            license='MIT (stb alternative A)', license_source='recomp-ui/' + source,
            license_line=text[:license_at].count('\n') + 1, license_sha256=source_hash))

    source = 'src/third_party/stb_image.h'
    raw = git(ui, 'show', revision + ':' + source)
    source_hash = hashlib.sha256(raw).hexdigest()
    if source_hash != _REVIEWED_STB_IMAGE_SOURCE_SHA256:
        raise ValueError('Independent UI DEFLATE-table source changed; review before packaging')
    text = raw.decode('utf-8')
    license_at = text.find('ALTERNATIVE A - MIT License')
    if license_at < 0 or 'Permission is hereby granted, free of charge' not in text[license_at:]:
        raise ValueError('Independent UI DEFLATE-table license requires review')
    declaration = r'static\s+const\s+int\s+stbi__zlength_extra\s*\[31\]\s*=\s*\{(.*?)\};'
    matches = list(re.finditer(declaration, text, re.S))
    if len(matches) != 1:
        raise ValueError('Reviewed UI DEFLATE table declaration is missing or ambiguous')
    match = matches[0]
    body = re.sub(r'/\*.*?\*/|//[^\n]*', '', match[1], flags=re.S)
    if not re.fullmatch(r'\s*(?:[0-9]+\s*,\s*)*[0-9]+\s*,?\s*', body):
        raise ValueError('Reviewed UI DEFLATE table must contain decimal elements')
    values = [int(value.strip()) for value in body.split(',') if value.strip()]
    if (len(values) != 31 or any(not 0 <= value <= 255 for value in values) or
            hashlib.sha256(bytes(values)).hexdigest() !=
            '340c10c3d5cad8ac3bbcdce66c2405c1816e712a2742bdaf84662b640c2a0af0'):
        raise ValueError('Reviewed UI DEFLATE table payload changed')
    # The observed representation stores every source element in one byte.
    # Require all 31 elements, with no allowance for following alignment.
    arrays.append(dict(values=values, element_bytes=1, signed=False,
        table='stbi__zlength_extra', source='recomp-ui/' + source,
        source_commit=revision, source_sha256=source_hash,
        source_line=text[:match.start()].count('\n') + 1,
        license='MIT (stb alternative A)', license_source='recomp-ui/' + source,
        license_line=text[:license_at].count('\n') + 1, license_sha256=source_hash))

    source = 'src/third_party/tinyfiledialogs.c'
    raw = git(ui, 'show', revision + ':' + source)
    source_hash = hashlib.sha256(raw).hexdigest()
    if source_hash != _REVIEWED_TINYFD_SOURCE_SHA256:
        raise ValueError('Independent UI dialog-literal source changed; review before packaging')
    if not raw.startswith(b'/* SPDX-License-Identifier: Zlib'):
        raise ValueError('Independent UI dialog-literal license requires review')
    lines = raw.decode('utf-8').splitlines(keepends=True)
    for name, line, size, payload_hash in _REVIEWED_TINYFD_LITERALS:
        if line > len(lines) or 'L"' not in lines[line - 1]:
            raise ValueError('Reviewed UI dialog-literal source line changed')
        # C translation-phase 2 removes physical backslash-newline pairs.
        # Decode only the first wide literal on this exact reviewed line.
        tail = re.sub(r'\\\r?\n', '', ''.join(lines[line - 1:]))
        match = re.search(r'\bL("(?:\\.|[^"\\])*")', tail, re.S)
        if not match:
            raise ValueError('Reviewed UI dialog wide literal is missing')
        payload = ast.literal_eval(match[1]).encode('utf-16-le') + b'\0\0'
        if len(payload) != size or hashlib.sha256(payload).hexdigest() != payload_hash:
            raise ValueError('Reviewed UI dialog-literal payload changed')
        arrays.append(dict(values=list(payload), element_bytes=1, signed=False,
            literal=name, encoding='UTF-16LE', source='recomp-ui/' + source,
            source_commit=revision, source_sha256=source_hash, source_line=line,
            payload_sha256=payload_hash, license='Zlib',
            license_source='recomp-ui/' + source, license_line=1,
            license_sha256=source_hash))
    for source, source_hash, license_source, license_hash, literals in _REVIEWED_UI_UTF8_SOURCES:
        raw = git(ui, 'show', revision + ':' + source)
        if hashlib.sha256(raw).hexdigest() != source_hash:
            raise ValueError('Independent UI UTF-8 literal source changed; review before packaging')
        license_blob = git(ui, 'show', revision + ':' + license_source)
        if (hashlib.sha256(license_blob).hexdigest() != license_hash or
                not license_blob.startswith((b'MIT License', b'The MIT License (MIT)'))):
            raise ValueError('Independent UI UTF-8 literal license changed; review before packaging')
        lines = raw.decode('utf-8').splitlines(keepends=True)
        for entry in literals:
            name, line, size, payload_hash, *literal_index = entry
            if not 1 <= line <= len(lines) or '"' not in lines[line - 1]:
                raise ValueError('Reviewed UI UTF-8 literal source line changed')
            tail = re.sub(r'\\\r?\n', '', ''.join(lines[line - 1:]))
            index = literal_index[0] if literal_index else 0
            match = next(islice(re.finditer(r'"(?:\\.|[^"\\])*"(?:\s*"(?:\\.|[^"\\])*")*', tail, re.S), index, index+1), None)
            if match is None:
                raise ValueError('Reviewed UI UTF-8 literal is missing')
            chunks = re.findall(r'"(?:\\.|[^"\\])*"', match[0])
            payload = ''.join(ast.literal_eval(chunk) for chunk in chunks).encode('utf-8') + b'\0'
            if len(payload) != size or hashlib.sha256(payload).hexdigest() != payload_hash:
                raise ValueError('Reviewed UI UTF-8 literal payload changed')
            arrays.append(dict(values=list(payload), element_bytes=1, signed=False,
                literal=name, encoding='UTF-8', source='recomp-ui/' + source,
                source_commit=revision, source_sha256=source_hash, source_line=line,
                payload_sha256=payload_hash, license='MIT',
                license_source='recomp-ui/' + license_source, license_sha256=license_hash))
    arrays.extend(independent_engine_and_title_arrays(cache, title, git))
    return arrays


def independent_engine_and_title_arrays(cache, title, git):
    """One pinned diagnostic and the exact metadata fields used as app names."""
    arrays = []
    revision = git(title, 'rev-parse', 'HEAD').decode('ascii').strip()
    if git(title, 'status', '--porcelain', '--untracked-files=all', '--ignore-submodules=none').strip():
        raise ValueError('Application-name proofs require clean title source')
    raw = git(title, 'show', revision+':release.json')
    release = json.loads(raw)
    config = release['variants'][cache['GBA_GAME_VARIANT']]['config']
    if Path(config).is_absolute() or '..' in Path(config).parts:
        raise ValueError('Application-name metadata must be a tracked title-relative path')
    config_raw = git(title, 'show', revision+':'+Path(config).as_posix())
    settings = tomllib.loads(config_raw.decode('utf-8'))
    license_blob = git(title, 'show', revision+':LICENSE')
    # The only automatic title-label route is a declared application name
    # also assigned to the compiled runtime's builtin_game_name in its hook.
    # Other title strings, arrays or metadata fields supply no proof.
    hook_source = 'src/main.cpp'
    hook_entry = git(title, 'ls-tree', 'HEAD', hook_source).split()
    hook_raw = git(title, 'show', revision+':'+hook_source) if hook_entry else b''
    hook = hook_raw.decode('utf-8')
    hook_code = re.sub(r'"(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/',
        lambda match: match[0] if match[0].startswith('"') else re.sub(r'[^\n]', ' ', match[0]),
        hook, flags=re.S)
    declarations = {}
    pattern = r'\b\w+\.builtin_game_name\s*=\s*("(?:\\.|[^"\\])*"(?:\s*"(?:\\.|[^"\\])*")*)\s*;'
    for match in re.finditer(pattern, hook_code, re.S):
        name = ''.join(ast.literal_eval(chunk) for chunk in re.findall(r'"(?:\\.|[^"\\])*"', match[1]))
        declarations[name] = dict(source='title/'+hook_source, source_commit=revision,
            source_sha256=hashlib.sha256(hook_raw).hexdigest(),
            source_line=hook[:match.start()].count('\n')+1,
            declaration='RunOptions.builtin_game_name')
    names = [('release.json', raw, 'name', release.get('name'))]
    names += [(config, config_raw, group+'.name', settings.get(group, {}).get('name'))
              for group in ('game', 'program')]
    for source, source_raw, field, name in names:
        if not name or name not in declarations:
            continue
        if not isinstance(name, str) or '\0' in name or len(name) > 512:
            raise ValueError('Application display name is not a bounded text label')
        payload = name.encode('utf-8')+b'\0'
        arrays.append(dict(values=list(payload), element_bytes=1, signed=False,
            encoding='UTF-8', source='title/'+source, source_commit=revision,
            source_sha256=hashlib.sha256(source_raw).hexdigest(), source_field=field,
            payload_sha256=hashlib.sha256(payload).hexdigest(),
            compiled_use=declarations[name],
            license='title metadata; see pinned title LICENSE', license_source='title/LICENSE',
            license_sha256=hashlib.sha256(license_blob).hexdigest()))
    engine = Path(cache['GBARECOMP_ROOT']).resolve()
    pin = git(title, 'ls-tree', 'HEAD', 'gbarecomp').split()
    engine_revision = git(engine, 'rev-parse', 'HEAD').decode('ascii').strip()
    if len(pin) != 4 or pin[0] != b'160000' or pin[2].decode('ascii') != engine_revision:
        raise ValueError('Independent engine literal must use the title-pinned revision')
    if git(engine, 'status', '--porcelain', '--untracked-files=all', '--ignore-submodules=none').strip():
        raise ValueError('Independent engine literal requires clean source')
    source = 'src/runtime/runtime.cpp'
    raw = git(engine, 'show', engine_revision+':'+source)
    if hashlib.sha256(raw).hexdigest() != '8bcbd64aea1a8da3c51de27accbce183eedf066541afb02029f211f595bb492d':
        raise ValueError('Reviewed engine diagnostic source changed')
    license_blob = git(engine, 'show', engine_revision+':LICENSE')
    if hashlib.sha256(license_blob).hexdigest() != 'ffcca38841adb694b6f380647e15f17c446a4d1656fed51a1e2041d064c94cc8':
        raise ValueError('Reviewed engine diagnostic licence changed')
    tail = ''.join(raw.decode('utf-8').splitlines(keepends=True)[3546:])
    match = re.search(r'"(?:\\.|[^"\\])*"(?:\s*"(?:\\.|[^"\\])*")*', tail, re.S)
    payload = ''.join(ast.literal_eval(chunk) for chunk in re.findall(r'"(?:\\.|[^"\\])*"', match[0])).encode('utf-8')+b'\0'
    if len(payload) != 80 or hashlib.sha256(payload).hexdigest() != '42f8ccd323423675c8d23ca2d4b7b299c485908d2c455c77a1b97f890631c52a':
        raise ValueError('Reviewed engine diagnostic payload changed')
    arrays.append(dict(values=list(payload), element_bytes=1, signed=False, encoding='UTF-8',
        literal='runtime_sdl_unavailable', source='gbarecomp/'+source, source_commit=engine_revision,
        source_sha256=hashlib.sha256(raw).hexdigest(), source_line=3547,
        payload_sha256=hashlib.sha256(payload).hexdigest(), license='PolyForm Noncommercial 1.0.0',
        license_source='gbarecomp/LICENSE', license_sha256=hashlib.sha256(license_blob).hexdigest()))
    return arrays


def source_array_proof(array):
    proof = {key: value for key, value in array.items() if key != 'values'}
    proof['proof_id'] = 'pinned-source:'+array['source']+':'+str(array.get('source_field', array.get('source_line')))
    proof['classification'] = ('complete application name from pinned title metadata'
        if array.get('source_field')
        else 'independent pinned-source UTF-16 dialog literal'
        if array.get('encoding') == 'UTF-16LE'
        else 'independent pinned-source UTF-8 literal'
        if array.get('encoding') == 'UTF-8'
        else 'independent permissive-source integer table')
    return proof


def independent_source_proof_entries(arrays):
    entries = dependency_proof_entries() + [source_array_proof(array) for array in arrays]
    for array in arrays:
        if array.get('literal') in _HEX_LITERAL_PAYLOADS:
            entries.append(dict(proof_id='hex-zero:'+array['literal'],
                classification='complete pinned-source hexadecimal digits with bounded zero adjacency',
                max_zero_prefix=7, max_zero_suffix=7))
    if any(array.get('literal') == 'launcher_lobby_mods_heading' for array in arrays):
        entries.append(dict(proof_id='ui-pair:launcher-lobby-mods',
            classification='independent source literal pair with bounded zero alignment',
            literals=['launcher_lobby_mods_heading', 'launcher_lobby_mods_help']))
    if any(array.get('table') == 'std_ac_chrominance_values' for array in arrays):
        entries.append(dict(proof_id='ui-pair:stb-jpeg-chrominance',
            classification='independent source table pair with bounded zero alignment',
            tables=['std_ac_chrominance_values', 'std_ac_chrominance_nrcodes']))
        for before, after in [('std_ac_chrominance_nrcodes', 'std_dc_chrominance_values'),
                              ('std_dc_chrominance_values', 'std_dc_chrominance_nrcodes')]:
            entries.append(dict(proof_id='ui-pair:'+before+'+'+after,
                classification='independent source table pair with bounded zero alignment',
                tables=[before, after]))
        entries.append(dict(proof_id='ui-triple:stb-chrominance-dc',
            classification='independent source table group with bounded zero alignment',
            tables=['std_ac_chrominance_nrcodes', 'std_dc_chrominance_values', 'std_dc_chrominance_nrcodes']))
        entries.append(dict(proof_id='ui-triple:stb-luminance-dc',
            classification='independent source table group with bounded zero alignment',
            tables=['std_ac_luminance_nrcodes', 'std_dc_luminance_values', 'std_dc_luminance_nrcodes']))
    if any(array.get('literal') == 'launcher_track_image_extension' for array in arrays):
        entries.append(dict(proof_id='ui-pair:track-image-help',
            classification='independent source literal pair with bounded zero alignment',
            literals=['launcher_track_image_extension', 'launcher_track_image_help']))
    return entries


def independent_source_ranges(blob, arrays):
    """Complete source constants and their bounded, source-proven alignment."""
    if len(blob) < 6:
        return []
    if blob[:2] == b'MZ' or blob[:4] == b'\x7fELF' and blob[5] == 1:
        order = 'little'
    elif blob[:4] == b'\x7fELF' and blob[5] == 2:
        order = 'big'
    else:
        return []
    regions = dependency_source_ranges(blob)
    for array in arrays:
        data = b''.join(value.to_bytes(array.get('element_bytes', 2), order,
            signed=array.get('signed', True)) for value in array['values'])
        at = blob.find(data)
        while at >= 0:
            proof = source_array_proof(array)
            regions.append(dict(proof, offset=at, bytes=len(data), byte_order=order))
            if _HEX_LITERAL_PAYLOADS.get(array.get('literal')) == data:
                before = after = 0
                while before < 7 and at > before and blob[at-before-1] == 0:
                    before += 1
                end = at+len(data)
                while after < 7 and end+after < len(blob) and blob[end+after] == 0:
                    after += 1
                regions.append(dict(proof, offset=at-before, bytes=len(data)+before+after,
                    proof_id='hex-zero:'+array['literal'], byte_order=order,
                    zero_prefix=before, zero_suffix=after,
                    classification='complete pinned-source hexadecimal digits with bounded zero adjacency'))
            at = blob.find(data, at + 1)

    # This reviewed heading/help pair can straddle its two zero alignment
    # bytes. Require both complete named payloads from the same pinned source,
    # exactly that gap and an eight-byte-aligned help literal. No other literal
    # receives a prefix/padding allowance.
    lobby = [region for region in regions
             if region.get('source') == 'recomp-ui/src/common/backends/imgui/launcher_imgui.cpp'
             and region.get('source_sha256') == _REVIEWED_LAUNCHER_IMGUI_SOURCE_SHA256]
    left = [region for region in lobby if region.get('literal') == 'launcher_lobby_mods_heading']
    right = [region for region in lobby if region.get('literal') == 'launcher_lobby_mods_help']
    for before in left:
        end = before['offset'] + before['bytes']
        for after in right:
            if (after['offset'] - end != 2 or after['offset'] % 8 or
                    blob[end:after['offset']] != b'\0\0'):
                continue
            proof = {key: value for key, value in before.items()
                     if key not in ('literal', 'source_line', 'payload_sha256',
                                    'offset', 'bytes', 'byte_order', 'classification')}
            regions.append(dict(proof, offset=before['offset'],
                proof_id='ui-pair:launcher-lobby-mods',
                bytes=after['offset'] + after['bytes'] - before['offset'], byte_order=order,
                literals=[before['literal'], after['literal']],
                source_lines=[before['source_line'], after['source_line']],
                payload_sha256s=[before['payload_sha256'], after['payload_sha256']],
                alignment_gap=dict(offset=end, bytes=2, all_zero=True, right_alignment=8),
                classification='independent source literal pair with bounded zero alignment'))

    track = [region for region in lobby if region.get('literal') == 'launcher_track_image_extension']
    help_text = [region for region in lobby if region.get('literal') == 'launcher_track_image_help']
    for before in track:
        end = before['offset']+before['bytes']
        for after in help_text:
            gap = after['offset']-end
            if 0 <= gap <= 7 and after['offset'] % 8 == 0 and blob[end:after['offset']] == bytes(gap):
                regions.append(dict(offset=before['offset'], bytes=after['offset']+after['bytes']-before['offset'],
                    proof_id='ui-pair:track-image-help',
                    classification='independent source literal pair with bounded zero alignment',
                    source_proofs=[before, after], alignment_gap=dict(offset=end, bytes=gap, all_zero=True)))

    # A window may straddle this pair's linker alignment. Require both exact
    # complete tables at the physical sites and at most 31 intervening zero
    # bytes. This grants no general padding, symbol, section or binary proof.
    jpeg_source = 'recomp-ui/src/third_party/stb_image_write.h'
    jpeg = [region for region in regions if region.get('source') == jpeg_source and
            region.get('source_sha256') == _REVIEWED_STB_WRITE_SOURCE_SHA256]
    left = [region for region in jpeg if region.get('table') == 'std_ac_chrominance_values']
    right = [region for region in jpeg if region.get('table') == 'std_ac_chrominance_nrcodes']
    for before in left:
        end = before['offset'] + before['bytes']
        for after in right:
            gap = after['offset'] - end
            if not 0 <= gap <= 31 or blob[end:after['offset']] != bytes(gap):
                continue
            proof = {key: value for key, value in before.items()
                     if key not in ('table', 'offset', 'bytes', 'byte_order', 'classification')}
            regions.append(dict(proof, offset=before['offset'],
                proof_id='ui-pair:stb-jpeg-chrominance',
                bytes=after['offset'] + after['bytes'] - before['offset'], byte_order=order,
                tables=[before['table'], after['table']],
                alignment_gap=dict(offset=end, bytes=gap, all_zero=True),
                classification='independent source table pair with bounded zero alignment'))
    for before_name, after_name in [('std_ac_chrominance_nrcodes', 'std_dc_chrominance_values'),
                                     ('std_dc_chrominance_values', 'std_dc_chrominance_nrcodes')]:
        for before in [region for region in jpeg if region.get('table') == before_name]:
            end = before['offset']+before['bytes']
            for after in [region for region in jpeg if region.get('table') == after_name]:
                gap = after['offset']-end
                if 0 <= gap <= 31 and blob[end:after['offset']] == bytes(gap):
                    regions.append(dict(offset=before['offset'], bytes=after['offset']+after['bytes']-before['offset'],
                        proof_id='ui-pair:'+before_name+'+'+after_name,
                        classification='independent source table pair with bounded zero alignment',
                        source_proofs=[before, after], alignment_gap=dict(offset=end, bytes=gap, all_zero=True)))
    # A 16-byte window can cross both alignment gaps around the complete
    # 12-byte DC value table. Require all three named standard JPEG tables.
    for channel in ('chrominance', 'luminance'):
        for middle in [region for region in jpeg if region.get('table') == 'std_dc_'+channel+'_values']:
            middle_end = middle['offset']+middle['bytes']
            for before in [region for region in jpeg if region.get('table') == 'std_ac_'+channel+'_nrcodes']:
                left_end = before['offset']+before['bytes']
                left_gap = middle['offset']-left_end
                if not 0 <= left_gap <= 31 or blob[left_end:middle['offset']] != bytes(left_gap):
                    continue
                for after in [region for region in jpeg if region.get('table') == 'std_dc_'+channel+'_nrcodes']:
                    right_gap = after['offset']-middle_end
                    if 0 <= right_gap <= 31 and blob[middle_end:after['offset']] == bytes(right_gap):
                        regions.append(dict(offset=before['offset'], bytes=after['offset']+after['bytes']-before['offset'],
                            proof_id='ui-triple:stb-'+channel+'-dc',
                            classification='independent source table group with bounded zero alignment',
                            source_proofs=[before, middle, after],
                            alignment_gaps=[dict(offset=left_end, bytes=left_gap, all_zero=True),
                                            dict(offset=middle_end, bytes=right_gap, all_zero=True)]))
    return sorted(regions, key=lambda region: region['offset'])


def independent_source_region(at, regions):
    """The first proof containing this whole window at this physical location."""
    return next((region for region in regions
                 if region['offset'] <= at and at + WINDOW <= region['offset'] + region['bytes']), None)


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


INSTRUCTION = re.compile(r'^\s*/\* ([0-9A-F]{8})\s+([0-9a-f]{8}) ([AT]) ')
FUNCTION = re.compile(r'^void (\w+)\(void\) \{')
COPY = re.compile(r'^/\* Byte-verified ROM copy from 0x([0-9A-F]{8}) \*/')
GUARD = re.compile(r'^const uint8_t ram_bytes_(\d+)\[\] = \{([\d,u]*)\};$')
IMMUTABLE_GUARD = re.compile(r'^/\* Immutable source guard (\d+): offset=0x([0-9A-F]{8}), '
                             r'size=(\d+), image_sha1=([0-9a-f]{40}) \*/$')
UNBOUND_GUARD = re.compile(r'^/\* Unbound source guard (\d+): size=(\d+) \*/$')
TEMPLATE = re.compile(r'^(.*?)ram_aot_(\d+)(?:_cart)?$')
OTHER_PATH = re.compile(rb'(?i)(?:[FG]:[\\/](?:Temp|Projects)[\\/]|C:[\\/]Users[\\/])[\x20-\x7e]{3,160}')
# A home folder in a Linux program is a build machine's.
ELF_PATH = re.compile(rb'/(?:home|Users)/[\w.-]{1,64}/[\x20-\x7e]{1,160}|/root/[\x20-\x7e]{3,160}|/mnt/[a-z]/[\x20-\x7e]{3,160}')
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
    """Describe decoded input sites; never grant an artifact-use exemption."""
    import tomllib
    guards, immutable, covered, origins = {}, {}, {}, {}
    unbound = set()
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
                match = IMMUTABLE_GUARD.match(line.rstrip())
                if match:
                    key = (dispatch.parent, prefix, int(match[1]))
                    offset, size = int(match[2], 16), int(match[3])
                    if size == 0 or offset > len(parts[0]['data']) or size > len(parts[0]['data']) - offset:
                        raise ValueError('Immutable RAM source guard exceeds the original image bounds')
                    descriptor = dict(offset=offset, size=size, sha1=match[4])
                    if key in immutable and immutable[key] != descriptor:
                        raise ValueError('Conflicting immutable RAM source guard descriptors')
                    immutable[key] = descriptor
                    covered[key] = bytearray(size)
                match = UNBOUND_GUARD.match(line.rstrip())
                if match:
                    key, size = (dispatch.parent, prefix, int(match[1])), int(match[2])
                    if size == 0 or size > len(parts[0]['data']):
                        raise ValueError('Unbound RAM source guard has invalid span size')
                    unbound.add(key)
                    covered[key] = bytearray(size)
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
                        if current not in covered:
                            raise ValueError('Generated RAM body has no corresponding source guard')
                        if current in unbound:
                            origins[current] = None
                        elif current in immutable:
                            source = 0x08000000 + immutable[current]['offset']
                            if pending_source is not None and pending_source != source:
                                raise ValueError('RAM source comment disagrees with immutable descriptor')
                            origins[current] = source
                        if pending_source is not None and current not in unbound:
                            origins[current] = pending_source
                        if current not in origins:
                            raise ValueError('Generated RAM body has no ROM source mapping')
                    pending_source = None
                match = INSTRUCTION.match(line)
                if not match:
                    continue
                pc, width = int(match[1], 16), 2 if match[3] == 'T' else 4
                opcode = int(match[2], 16).to_bytes(4, 'little')[:width]
                sites += 1
                if current is not None:
                    if canonical is None:
                        canonical = pc
                    offset = pc - canonical
                    if offset < 0 or offset + width > len(covered[current]):
                        raise ValueError('Generated RAM instruction exceeds its source guard')
                    covered[current][offset:offset + width] = b'\x01' * width
                    # Prepared/prefixed images can differ from the original.
                    # Only matching decoded opcodes describe original-input
                    # positions; source descriptors do not whitelist payloads.
                    if origins[current] is None:
                        continue  # Explicitly untrusted: no original-input annotation.
                    origin = origins[current] - 0x08000000 + offset
                    image = parts[0]['data']
                    if 0 <= origin <= len(image) - width and image[origin:origin + width] == opcode:
                        parts[0]['code'][origin:origin + width] = b'\x01' * width
                elif bios_corpus and len(parts) > 1 and pc + width <= len(parts[1]['data']):
                    if 1 not in validated:
                        raise ValueError('BIOS instruction evidence lacks its generated input identity')
                    if parts[1]['data'][pc:pc + width] == opcode:
                        parts[1]['code'][pc:pc + width] = b'\x01' * width
                elif original_corpus:
                    sources = {source + pc - address for address, source, size in copies
                               if address <= pc and pc + width <= address + size}
                    if len(sources) > 1:
                        continue  # Ambiguous copies are explained by their exact RAM views.
                    source = next(iter(sources)) if sources else pc
                    offset = source - 0x08000000
                    if (0 <= offset <= len(parts[0]['data']) - width and
                            parts[0]['data'][offset:offset + width] == opcode):
                        parts[0]['code'][offset:offset + width] = b'\x01' * width
    if not sites:
        raise ValueError('No emitted instruction provenance found')
    for key in covered:
        if not any(covered[key]):
            raise ValueError('Generated RAM guard has no decoded instruction provenance')
    # Retain the old return slot for callers, but never construct a byte-value
    # whitelist: decoded input bytes do not prove the use of a binary copy.
    return set(), sites


def classify_binary(blob, parts, content, fingerprints, source_ranges=()):
    """Report every unproved physical match, with input provenance separate.

    Hashes only select candidates. Exact original bytes and validated PE slots
    decide every finding, so fingerprint collisions grant no exemption. The
    legacy ``content`` argument is ignored: it is not artifact-use evidence.
    Consecutive window starts merge only under the same binary/input mapping;
    each merged row therefore preserves every physical start and its origin.
    """
    del content
    relocated = pe_relocation_bytes(blob)
    positions_cache = {}
    matched = [bytearray(len(part['data'])) for part in parts]
    occurrences = [[] for _ in parts]
    last_mapping = [{} for _ in parts]
    accepted = [[] for _ in parts]
    last_accepted = [{} for _ in parts]
    for at in range(len(blob) - WINDOW + 1):
        window = blob[at:at + WINDOW]
        if hash(window) not in fingerprints:
            continue
        # Proof belongs to this exact binary location. A second copy must
        # receive its own classification, even when the bytes are equal.
        proof = independent_source_region(at, source_ranges)
        if proof is None and any(index in relocated for index in range(at, at + WINDOW)):
            continue  # Pointer proof never exempts another physical copy.
        if window not in positions_cache:
            positions = []
            if not trivial(window):
                for number, part in enumerate(parts):
                    offset = part['data'].find(window)
                    while offset >= 0:
                        positions.append((number, offset))
                        offset = part['data'].find(window, offset + 1)
            # Cache only value-derived facts. Never cache a location-dependent
            # source/pointer exemption or omit later physical occurrences.
            positions_cache[window] = positions
        positions = positions_cache[window]
        if proof is not None:
            # Accepted, but still reported: each original-image run names the
            # proof class and the proof region that accepted it.
            for number, offset in positions:
                key = (offset - at, proof['offset'], proof['classification'])
                previous = last_accepted[number].get(key)
                if previous is not None and at == previous['binary_offset'] + previous['bytes'] - WINDOW + 1:
                    previous['bytes'] += 1
                else:
                    row = dict(binary_offset=at, input_offset=offset, bytes=WINDOW,
                               classification=proof['classification'],
                               proof_id=proof['proof_id'],
                               proof_offset=proof['offset'], proof_bytes=proof['bytes'])
                    accepted[number].append(row)
                    last_accepted[number][key] = row
            continue
        for number, offset in positions:
            matched[number][offset:offset + WINDOW] = b'\x01' * WINDOW
            mapping = offset - at
            previous = last_mapping[number].get(mapping)
            if previous is not None and at == previous['binary_offset'] + previous['matched_windows']:
                previous['matched_windows'] += 1
                previous['bytes'] += 1
            else:
                occurrence = dict(binary_offset=at, input_offset=offset,
                                  bytes=WINDOW, matched_windows=1)
                occurrences[number].append(occurrence)
                last_mapping[number][mapping] = occurrence
    report = []
    for part, findings, physical, proven in zip(parts, matched, occurrences, accepted):
        for occurrence in physical:
            start, size = occurrence['input_offset'], occurrence['bytes']
            occurrence.update(decoded_input_bytes=sum(part['code'][start:start + size]),
                classification='original-image match without source-proven artifact use',
                runtime_use='unknown; decoded input is not proof of binary use')
        physical.sort(key=lambda occurrence: (occurrence['binary_offset'], occurrence['input_offset']))
        # Count unique physical bytes without allocating another binary-sized
        # bitmap. Different input origins may describe the same binary range.
        binary_bytes, end = 0, 0
        for occurrence in physical:
            start, stop = occurrence['binary_offset'], occurrence['binary_offset'] + occurrence['bytes']
            binary_bytes += max(0, stop - max(start, end))
            end = max(end, stop)
        decoded = sum(bool(value) and bool(part['code'][index])
                      for index, value in enumerate(findings))
        report.append(dict(input=part['name'], sha1=part['sha1'], bytes=len(part['data']),
            code_positions=sum(part['code']), code_bytes_found=decoded,
            code_evidence='decoded original-input positions only; no artifact-use exemption',
            data_bytes_found=sum(findings), binary_bytes_found=binary_bytes,
            binary_occurrences=physical,
            accepted_occurrences=proven,
            accepted_by_class={name: sum(row['bytes'] for row in proven if row['classification'] == name)
                               for name in sorted({row['classification'] for row in proven})},
            first_data_offsets=list(islice((index for index, value in enumerate(findings) if value), 16)),
            unexplained_runs=[dict(offset=start, bytes=end-start,
                decoded_input_bytes=sum(part['code'][start:end]),
                classification='original-image match without source-proven artifact use',
                runtime_use='not established by static artifact inspection')
                for start, end in marked_runs(findings)]))
    return report


def input_evidence(args, build, cache, rom, bios):
    source_arrays = independent_source_arrays(cache)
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
    return source_arrays, parts, content, sites, fingerprints


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--paths-only', action='store_true',
                        help='Check build paths without reading original images or generated code')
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
        rom = (args.rom or Path(cache['GBARECOMP_ROM'])).resolve(strict=not args.paths_only)
        bios = args.bios or (Path(cache['GBARECOMP_BIOS']) if cache.get('GBARECOMP_BIOS') else None)
        if not args.paths_only:
            source_arrays, parts, content, sites, fingerprints = input_evidence(args, build, cache, rom, bios)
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
        matched_proofs = set()
        accepted_bytes_by_class = {}
        failed = False
        for binary in sorted(binaries):
            with binary.open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as blob:
                hits = path_hits(blob, paths)
                other = sorted({match.group().decode('ascii', 'replace') for match in OTHER_PATH.finditer(blob)})
                other += sorted({match.group().decode('utf-16-le', 'replace') for match in OTHER_PATH16.finditer(blob)})
                if blob[:4] == b'\x7fELF':
                    other += sorted({match.group().decode('ascii', 'replace') for match in ELF_PATH.finditer(blob)})
                name = binary.relative_to(stage).as_posix() if stage and binary.is_relative_to(stage) else binary.name
                result = dict(binary=name, sha256=hashlib.sha256(blob).hexdigest(),
                              build_paths=hits, other_machine_paths=other, engine_built=binary in owned)
                output.append(result)
                failed |= bool(hits) or (binary in owned and bool(other))
                if args.paths_only:
                    if hits or (binary in owned and other):
                        print(name, 'machine paths:', hits, other, file=sys.stderr)
                    continue
                source_ranges = independent_source_ranges(blob, source_arrays)
                matched_proofs.update(region['proof_id'] for region in source_ranges)
                report = classify_binary(blob, parts, content, fingerprints, source_ranges)
                for row in report:
                    for classification, count in row['accepted_by_class'].items():
                        accepted_bytes_by_class[classification] = accepted_bytes_by_class.get(classification, 0) + count
                result.update(inputs=report, independent_source_ranges=source_ranges)
                failed |= any(row['data_bytes_found'] for row in report)
                print(name, 'original-data-bytes='+str(sum(row['data_bytes_found'] for row in report)),
                      'proven-accepted-bytes='+str(sum(sum(row['accepted_by_class'].values()) for row in report)),
                      'build-paths='+str(len(hits)), 'other-paths='+str(len(other)), flush=True)
        if args.paths_only:
            if args.json:
                args.json.parent.mkdir(parents=True, exist_ok=True)
                args.json.write_text(json.dumps(dict(scope='paths', binaries=output), indent=2)+'\n', encoding='utf-8')
            print('FAIL: build-machine paths require review' if failed else 'PASS: build paths checked')
            return int(failed)
        unused = [entry for entry in independent_source_proof_entries(source_arrays)
                  if entry['proof_id'] not in matched_proofs]
        if args.json:
            args.json.parent.mkdir(parents=True, exist_ok=True)
            args.json.write_text(json.dumps(dict(window=WINDOW, instruction_sites=sites, binaries=output,
                proven_accepted_bytes_by_class=accepted_bytes_by_class,
                unused_proof_entries=unused), indent=2)+'\n', encoding='utf-8')
        print('proven-accepted-bytes-by-class='+json.dumps(accepted_bytes_by_class, sort_keys=True),
              'unused-proof-entries='+str(len(unused)), flush=True)
        if failed:
            print('FAIL: original data or build-machine paths require review', file=sys.stderr)
            return 1
        print('PASS: no unexplained original-image data or own build paths; artifact inspection only')
        return 0
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    sys.exit(main())
