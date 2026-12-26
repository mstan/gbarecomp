#!/usr/bin/env python3
"""Package a built title with UI, own artwork and catalog; never publishes."""
from pathlib import Path
import argparse, hashlib, json, os, shutil, subprocess, sys, tarfile, zipfile
import re
sys.path.insert(0, str(Path(__file__).resolve().parent))
import linux_package
from consumer_build import pinned_source, resolve_release_version, stage_relative_files, stage_runtime_files
from require_release import require_release

ROOT = None
META = None
PACKAGER = Path(__file__).resolve().parents[1]

def run(*args,**kwargs): subprocess.run(list(map(str,args)),check=True,**kwargs)
def sha(path): return hashlib.sha256(path.read_bytes()).hexdigest()

def release_sources(root, engine, ui, expected=None):
    """Require clean pinned sources, including initialized nested dependencies."""
    identities, visited = {}, set()

    def inspect(source, label):
        source = source.resolve()
        if source in visited:
            return
        visited.add(source)
        dirty = subprocess.check_output(
            ['git', 'status', '--porcelain=v1', '--untracked-files=all',
             '--ignore-submodules=none'], cwd=source, text=True).strip()
        if dirty:
            raise ValueError(f'Refusing packaging: {label} source must be clean '
                             f'(tracked and untracked files):\n{dirty}')
        identities[label] = subprocess.check_output(
            ['git', 'rev-parse', 'HEAD'], cwd=source, text=True).strip()
        entries = subprocess.check_output(
            ['git', 'ls-files', '--stage', '-z'], cwd=source).split(b'\0')
        for entry in entries:
            if not entry.startswith(b'160000 '):
                continue
            fields, name = entry.split(b'\t', 1)
            child = source / os.fsdecode(name)
            # Uninitialized optional dependencies contain no local source.
            # Initialized dependencies must have their exact recorded gitlink.
            if (child / '.git').exists():
                actual = subprocess.check_output(
                    ['git', 'rev-parse', 'HEAD'], cwd=child, text=True).strip()
                if actual != fields.split()[1].decode('ascii'):
                    raise ValueError(f'Refusing packaging: {label}/{os.fsdecode(name)} '
                                     'does not match its recorded dependency commit')
                inspect(child, label + '/' + os.fsdecode(name))

    for module, source in (('gbarecomp', engine), ('recomp-ui', ui)):
        pinned_source(root, module, source)
    for label, source in (('title', root), ('engine', engine), ('ui', ui), ('packager', PACKAGER)):
        inspect(source, label)
    if expected is not None and identities != expected:
        raise ValueError('Refusing packaging: source commits changed during packaging')
    return identities


def tracked_title_inputs(root, inputs, mods):
    """Ignored local files may be outputs, but cannot become shipped inputs."""
    tracked = set(subprocess.check_output(
        ['git', 'ls-files', '--cached', '-z'], cwd=root).split(b'\0'))
    for source in inputs:
        if source is None:
            continue
        for path in source.rglob('*') if source.is_dir() else (source,):
            if mods and path.is_relative_to(mods) and path.name == 'state.toml':
                continue  # The mod-state file is explicitly excluded from staging.
            if path.is_symlink() or getattr(path, 'is_junction', lambda: False)():
                raise ValueError(f'Refusing linked packaging input: {path.relative_to(root)}')
            if path.is_file() and os.fsencode(path.relative_to(root).as_posix()) not in tracked:
                raise ValueError(f'Refusing untracked packaging input: {path.relative_to(root)}')


def title_path(key, default=None):
    """Optional title-owned packaging data, never a build-machine side input."""
    value = META.get(key, default)
    if value is None:
        return None
    if not isinstance(value, str):
        raise ValueError(f'release.json {key} must be a relative path or null')
    source = (ROOT/value).resolve()
    if not source.is_relative_to(ROOT):
        raise ValueError(f'release.json {key} must stay inside the title repository')
    if not source.exists():
        if key in META:
            raise ValueError(f'Missing declared packaging input: {source}')
        return None
    return source

def stage_windows_dependencies(stage, mingw):
    """Follow imports so optional UI/rendering libraries are packaged completely."""
    pending = [*stage.glob('*.exe'), *stage.glob('*.dll')]
    seen = set()
    while pending:
        binary = pending.pop()
        if binary.name.lower() in seen: continue
        seen.add(binary.name.lower())
        imports = subprocess.check_output([str(mingw/'bin/objdump.exe'), '-p', str(binary)],
                                          text=True, errors='replace')
        for name in re.findall(r'DLL Name:\s*(\S+)', imports):
            local, source = stage/name, mingw/'bin'/name
            if not local.exists() and source.is_file(): shutil.copy2(source, local)
            if local.is_file(): pending.append(local)

def stage_windows_rom_archive(stage, cache, mingw):
    """Stage the configured archive DLL before the SDK dependency search."""
    if cache.get('GBARECOMP_ROM_ARCHIVES', 'OFF').upper() not in ('ON', 'TRUE', 'YES', '1'):
        return None
    library = Path(cache.get('LibArchive_LIBRARY', '')).resolve()
    include = Path(cache.get('LibArchive_INCLUDE_DIR', '')).resolve()
    if not library.is_file() or library.parent.name.lower() not in ('lib', 'bin'):
        raise ValueError('Archive packaging requires the configured LibArchive_LIBRARY in its install prefix')
    prefix = library.parent.parent
    header = include/'archive.h'
    if header != prefix/'include/archive.h' or not header.is_file():
        raise ValueError('Configured archive library and header must belong to the same install prefix')
    version = re.search(r'^\s*#define\s+ARCHIVE_VERSION_NUMBER\s+(\d+)\s*$',
                        header.read_text(encoding='utf-8'), re.MULTILINE)
    if not version or int(version[1]) != 3008011:
        raise ValueError('The Windows archive runtime and notices recipe requires libarchive 3.8.11')
    names = set()
    for exe in stage.glob('*.exe'):
        imports = subprocess.check_output([str(mingw/'bin/objdump.exe'), '-p', str(exe)],
                                          text=True, errors='replace')
        names.update(name for name in re.findall(r'DLL Name:\s*(\S+)', imports)
                     if re.fullmatch(r'(?:lib)?archive[-\w.]*\.dll', name, re.IGNORECASE))
    if not names:
        return prefix  # A static archive link still needs its matching notices.
    if len(names) != 1:
        raise ValueError('Archive-enabled Windows executable must import one configured libarchive DLL')
    name = names.pop()
    candidates = [path for path in (prefix/'bin'/name, prefix/'lib'/name) if path.is_file()]
    if not candidates:
        raise ValueError(f'Configured archive runtime {name} is missing from its install prefix')
    dll = candidates[0]
    if any(sha(path) != sha(dll) for path in candidates[1:]):
        raise ValueError('Conflicting archive DLLs exist in the configured install prefix')
    # A fresh process cannot accidentally verify an older DLL already loaded by
    # packaging. Its dependency search is limited to the prefix and chosen SDK.
    loader = '''import ctypes, os, sys
handles = [os.add_dll_directory(path) for path in sys.argv[2:] if os.path.isdir(path)]
library = ctypes.CDLL(sys.argv[1])
library.archive_version_number.argtypes = []
library.archive_version_number.restype = ctypes.c_int
print(library.archive_version_number())
'''
    result = subprocess.run([sys.executable, '-B', '-c', loader, str(dll),
                             str(prefix/'bin'), str(prefix/'lib'), str(mingw/'bin')],
                            capture_output=True, text=True)
    if result.returncode or result.stdout.strip() != version[1]:
        reason = result.stderr.strip() or result.stdout.strip()
        raise ValueError(f'Configured archive DLL does not match its header version: {reason}')
    shutil.copy2(dll, stage/name)
    return prefix

def stage_build_runtime_files(build, stage, meta):
    files = meta.get('build_runtime_files', {})
    if not isinstance(files, dict):
        raise ValueError('build_runtime_files must map build-relative paths to package-relative paths')
    stage_relative_files(build, stage, files, 'build_runtime_files')

def stage_hqx(build, stage, cache):
    """The engine's dynamically loaded module is absent from executable imports."""
    if cache.get('GBARECOMP_ENABLE_HQ2X', 'OFF').upper() not in ('ON', 'TRUE', 'YES', '1'):
        return
    suffix = '.dll' if os.name == 'nt' else '.dylib' if sys.platform == 'darwin' else '.so'
    module = 'gbarecomp-hqx' + suffix
    for name in ('COPYING', 'CMakeLists.txt'):
        if not (build/'third-party/hqx'/name).is_file():
            raise ValueError('Enabled HQx requires its complete staged corresponding source and notices')
    stage_relative_files(build, stage, {module: module, 'third-party/hqx': 'third-party/hqx'}, 'HQx runtime')

def rasterize_android_icon(source, destination, size=256):
    """Move the existing filled M/L/H/V/Z Android-vector icon recipe here."""
    import struct
    import xml.etree.ElementTree as ET
    import zlib

    android = '{http://schemas.android.com/apk/res/android}'

    def parse_path(data):
        tokens = re.findall(r'[A-Za-z]|-?\d*\.?\d+', data)
        polygons, current, x, y, command, index = [], [], 0.0, 0.0, None, 0
        while index < len(tokens):
            token = tokens[index]
            if token.isalpha():
                if token not in 'MLHVZmlhvz':
                    raise ValueError(f'Unsupported Android icon path command: {token}')
                command = token
                index += 1
                if command in 'Zz':
                    if current:
                        polygons.append(current)
                    current = []
                continue
            if command is None:
                raise ValueError('Android icon path must start with a command')
            relative = command.islower()
            kind = command.upper()
            if kind in 'ML':
                nx, ny = float(tokens[index]), float(tokens[index + 1])
                index += 2
                x, y = (x + nx, y + ny) if relative else (nx, ny)
                if kind == 'M' and current:
                    polygons.append(current)
                    current = []
                current.append((x, y))
                command = 'l' if relative else 'L'
            elif kind == 'H':
                value = float(tokens[index]); index += 1
                x = x + value if relative else value
                current.append((x, y))
            elif kind == 'V':
                value = float(tokens[index]); index += 1
                y = y + value if relative else value
                current.append((x, y))
            else:
                raise ValueError(f'Unsupported Android icon path command: {command}')
        if current:
            polygons.append(current)
        return polygons

    def inside(polygon, px, py):
        hit = False
        for index, (x1, y1) in enumerate(polygon):
            x2, y2 = polygon[(index + 1) % len(polygon)]
            if (y1 > py) != (y2 > py) and px < (x2 - x1) * (py - y1) / (y2 - y1) + x1:
                hit = not hit
        return hit

    root = ET.parse(source).getroot()
    if root.tag != 'vector':
        raise ValueError('XML AppImage icons must be filled-path Android vectors')
    width, height = float(root.get(android + 'viewportWidth')), float(root.get(android + 'viewportHeight'))
    if width <= 0 or height <= 0:
        raise ValueError('Android icon viewport dimensions must be positive')
    layers = []
    for path in root.iter('path'):
        color = path.get(android + 'fillColor', '').lstrip('#')
        if not re.fullmatch(r'[0-9A-Fa-f]{6}', color):
            raise ValueError('Android icon paths require an RGB fill color')
        layers.append((parse_path(path.get(android + 'pathData', '')),
                       tuple(int(color[index:index + 2], 16) for index in (0, 2, 4))))
    supersampling = 4
    rows = []
    for yy in range(size):
        row = bytearray()
        for xx in range(size):
            accumulated = [0, 0, 0]
            for sy in range(supersampling):
                for sx in range(supersampling):
                    px = (xx + (sx + 0.5) / supersampling) * width / size
                    py = (yy + (sy + 0.5) / supersampling) * height / size
                    rgb = (0, 0, 0)
                    for polygons, color in layers:
                        if any(inside(polygon, px, py) for polygon in polygons):
                            rgb = color
                    for channel in range(3):
                        accumulated[channel] += rgb[channel]
            row += bytes(value // (supersampling * supersampling) for value in accumulated) + b'\xff'
        rows.append(b'\x00' + bytes(row))

    def chunk(tag, payload):
        return (struct.pack('>I', len(payload)) + tag + payload +
                struct.pack('>I', zlib.crc32(tag + payload)))
    destination.write_bytes(b'\x89PNG\r\n\x1a\n' +
        chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 6, 0, 0, 0)) +
        chunk(b'IDAT', zlib.compress(b''.join(rows), 9)) + chunk(b'IEND', b''))

def main():
    global ROOT, META
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--project-root',type=Path,required=True)
    p.add_argument('--engine',type=Path)
    p.add_argument('--ui',type=Path)
    p.add_argument('--mingw-root',type=Path,default=Path(os.environ.get('MINGW_PREFIX','C:/msys64/mingw64')))
    p.add_argument('--build-dir',type=Path,required=True)
    p.add_argument('--variant')
    p.add_argument('--version',help='Release version override; otherwise use release.json')
    p.add_argument('--out-dir',type=Path,help='Fresh packaging destination (default: release-stage)')
    a=p.parse_args(); ROOT=a.project_root.resolve()
    windows=os.name=='nt'
    if not windows and not sys.platform.startswith('linux'): p.error('Packages are made for Windows and Linux only')
    engine=(a.engine or ROOT/'gbarecomp').resolve()
    ui=(a.ui or ROOT/'recomp-ui').resolve()
    try:
        sources=release_sources(ROOT,engine,ui)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        p.error(str(error))
    META=json.loads((ROOT/'release.json').read_text())
    try:
        META['version']=resolve_release_version(META,a.version,required=True)
        docs=title_path('docs','docs')
        launcher=title_path('launcher','recomp/launcher')
        mods=title_path('mods','mods/preloaded')
        artwork=title_path('artwork',META.get('boxart','recomp/launcher/boxart.tga'))
        icon=title_path('icon','recomp/launcher/boxart.png')
        if icon and icon.suffix.lower() not in ('.png', '.svg', '.xml'):
            raise ValueError('AppImage icon must be a title-owned PNG, SVG or Android vector XML')
    except ValueError as error:
        p.error(str(error))
    a.variant=a.variant or META['default_variant']
    if a.variant not in META['variants']: p.error('Unknown title variant: '+a.variant)
    META['target']=META['variants'][a.variant].get('target',META['target'])
    build=a.build_dir.resolve()
    try:
        cache=require_release(build)
    except (OSError, ValueError) as error:
        p.error(str(error))
    title_inputs=[ROOT/'release.json',ROOT/META['variants'][a.variant]['config'],
                  docs,launcher,mods,artwork,icon]
    title_inputs += [ROOT/value for value in META.get('runtime_files', [])]
    title_inputs += [ROOT/name for name in ('README.md','LICENSE','PERMISSIONS.md','baserom.md')
                     if (ROOT/name).is_file()]
    try:
        tracked_title_inputs(ROOT,title_inputs,mods)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        p.error(str(error))
    target=META['target']
    name=f'{target}-{a.variant}-{"windows" if windows else "linux"}-x64-v{META["version"]}'
    out=(a.out_dir or ROOT/'release-stage').resolve(); out.mkdir(parents=True,exist_ok=True)
    # Fail on existing staging instead of deleting a user's directory.
    stage=out/name; stage.mkdir()
    exe=target+('.exe' if windows else '')
    shutil.copy2(build/exe,stage/exe)
    if (build/'assets').is_dir():
        shutil.copytree(build/'assets',stage/'assets')
    try:
        stage_hqx(build, stage, cache)
    except (OSError, ValueError) as error:
        p.error(str(error))
    if mods:
        shutil.copytree(mods,stage/'mods',ignore=shutil.ignore_patterns('state.toml'))
    if docs:
        shutil.copytree(docs,stage/'docs')
    if launcher:
        shutil.copytree(launcher,stage/'recomp/launcher')
    for file in ('README.md','LICENSE', 'PERMISSIONS.md','baserom.md'):
        if (ROOT/file).is_file(): shutil.copy2(ROOT/file,stage/file)
    try:
        stage_runtime_files(ROOT,stage,META)
        stage_build_runtime_files(build,stage,META)
    except (OSError, ValueError) as error:
        p.error(str(error))
    config=META['variants'][a.variant]['config']
    (stage/config).parent.mkdir(parents=True,exist_ok=True)
    shutil.copy2(ROOT/config,stage/config)
    if META.get('package'):
        required=stage/'mods/packages'/META['package']/'1.0.0/manifest.toml'
        if not required.is_file(): raise SystemExit('Missing game-owned mod catalog')
    if artwork and (stage/'assets/img/boxart.tga').read_bytes()!=artwork.read_bytes():
        raise SystemExit('Wrong title boxart staged')
    archive_root = None
    if not windows:
        try:
            linux_package.stage_libraries(build, stage, target)
        except (OSError, ValueError) as error:
            p.error(str(error))
    if windows:
        try:
            archive_root = stage_windows_rom_archive(stage, cache, a.mingw_root)
            for dll in ('SDL2.dll','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','zlib1.dll','libEGL.dll','libGLESv2.dll'):
                shutil.copy2(a.mingw_root/'bin'/dll,stage/dll)
            stage_windows_dependencies(stage, a.mingw_root)
        except (OSError, ValueError, subprocess.CalledProcessError) as error:
            p.error(str(error))
    notices=[sys.executable,Path(__file__).with_name('collect_licenses.py'),engine,a.ui or ROOT/'recomp-ui',stage/'licenses','--title-root',ROOT,'--build-dir',build,'--shipped-dir',stage,'--cache-dir',build/'release-license-cache','--program',exe]
    if windows: notices+=['--mingw',a.mingw_root]
    if archive_root: notices+=['--archive-root',archive_root]
    run(*notices)
    # Opt-in source catalog; the owner QA copy is pre-enabled separately.
    for file in stage.rglob('*'):
        if file.is_file() and (file.suffix.lower() in ('.gba','.bin','.sav','.cap') or
           file.name in ('rom.cfg','rom-usa.cfg','bios.cfg','state.toml') or
           'psx.enhancement.cd-speed' in str(file) or 'psx.enhancement.fast-loading' in str(file)):
            raise SystemExit(f'Forbidden private data/loading package: {file}')
    provenance=dict(repository=META['repository'],version=META['version'],variant=a.variant,
        source=sources['title'],source_dirty=False,
        pins={mod:subprocess.check_output(['git','ls-tree','HEAD',mod],cwd=ROOT,text=True).split()[2] for mod in ('gbarecomp','recomp-ui')},
        executable_sha256=sha(stage/exe))
    # A pinned title can be packaged by a newer checkout of these tools.
    if sources.get('packager',provenance['pins']['gbarecomp'])!=provenance['pins']['gbarecomp']: provenance['packager']=sources['packager']
    (stage/'build-info.json').write_text(json.dumps(provenance,indent=2)+'\n')
    inspection=[sys.executable,Path(__file__).with_name('check_release_artifact.py'),
        '--build-dir',build,'--paths-only',
        '--stage-dir',stage,'--owned',stage/exe,'--json',build/'release-artifact-check.json']
    hqx=stage/('gbarecomp-hqx'+('.dll' if windows else '.dylib' if sys.platform=='darwin' else '.so'))
    if hqx.is_file(): inspection+=['--owned',hqx]
    if windows and archive_root:
        for archive_dll in stage.iterdir():
            if archive_dll.is_file() and re.fullmatch(r'(?:lib)?archive[-\w.]*\.dll', archive_dll.name, re.IGNORECASE):
                inspection+=['--owned',archive_dll]
    run(*inspection)
    try:
        release_sources(ROOT,engine,ui,expected=sources)
        tracked_title_inputs(ROOT,title_inputs,mods)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        p.error(str(error))
    if windows:
        archive=out/(name+'.zip')
        with zipfile.ZipFile(archive,'w',zipfile.ZIP_DEFLATED) as z:
            for file in stage.rglob('*'):
                if file.is_file(): z.write(file,Path(name)/file.relative_to(stage))
        with zipfile.ZipFile(archive) as z:
            if z.testzip(): raise SystemExit('Archive CRC failure')
    else:
        # Portable directory archive as well as the launchable AppImage.
        archive=out/(name+'.tar.gz')
        with tarfile.open(archive,'w:gz') as t: t.add(stage,arcname=name)
        # A title without a committed supported icon still
        # receives the portable directory archive, without inventing artwork.
        if icon:
            image=out/(name+'.AppImage')
            runtime=json.loads((PACKAGER/'tools/notices/catalog.json').read_text(encoding='utf-8'))['appimage_runtime']
            try:
                digest=linux_package.appimage(stage,image,build/'appimage',target,META['name'],config,icon,
                                              rasterize_android_icon,runtime)
            except (OSError, ValueError, subprocess.CalledProcessError) as error:
                p.error(str(error))
            Path(str(image)+'.sha256').write_text(digest+'  '+image.name+'\n')
            print('PACKAGED',image,digest,flush=True)
        elif META.get('appimage'):
            raise SystemExit('AppImage packaging requires release.json icon (PNG, SVG or Android vector XML)')
    (out/(name+'.sha256')).write_text(sha(archive)+'  '+archive.name+'\n')
    print('PACKAGED',archive,sha(archive),flush=True)

if __name__=='__main__': main()
