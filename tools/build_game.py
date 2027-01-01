#!/usr/bin/env python3
"""Build a recursive title checkout from its original cartridge image."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "external/shared-cores/recomp-platform-core"))
from recomp_build import build_command, configuration, configure_command
from recomp_toolchain import cmake_compilers, prepend_path


def run(argv, cwd=None):
    print('+', *map(str, argv), flush=True)
    subprocess.run(list(map(str, argv)), cwd=cwd, check=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    source = p.add_mutually_exclusive_group(required=True)
    source.add_argument('--project-root', type=Path)
    source.add_argument('--repo', help='Title repository URL; clone recursively into --checkout-dir')
    p.add_argument('--checkout-dir', type=Path)
    p.add_argument('--rom', type=Path, required=True)
    p.add_argument('--bios', type=Path)
    p.add_argument('--target', required=True)
    p.add_argument('--build-dir', type=Path, required=True)
    p.add_argument('--cache-dir', type=Path)
    p.add_argument('--engine', type=Path, help='Explicit engine preview checkout during integration')
    p.add_argument('--ui', type=Path, help='Explicit shared launcher preview checkout')
    p.add_argument('--profile', choices=('quick', 'review', 'release'), default='quick')
    p.add_argument('--execution-profile', choices=('hle', 'lle', 'qa-stop'), default='hle')
    p.add_argument('--jobs', type=int, default=os.getenv('CMAKE_BUILD_PARALLEL_LEVEL') or 2)
    p.add_argument('--mingw-root', type=Path, default=Path('C:/msys64/mingw64') if os.name == 'nt' else None)
    p.add_argument('--cmake', default='cmake')
    p.add_argument('--cmake-arg', action='append', default=[],
                   help='Additional configure argument; repeat as --cmake-arg=-DNAME=VALUE')
    a = p.parse_args()
    if a.jobs < 1:
        p.error('--jobs must be positive')
    if not a.rom.is_file() or (a.bios and not a.bios.is_file()):
        p.error('Supply existing original input files')
    build = a.build_dir.resolve()
    cache = (a.cache_dir or build.parent / 'gbarecomp-cache').resolve()
    root = (a.project_root or a.checkout_dir or Path('.')).resolve()
    for directory in (build, cache, root if a.repo else build):
        if directory.drive.lower() == 'c:':
            p.error('Generated files and new clones must be on a non-C: drive')
    temp = cache / 'temp'
    temp.mkdir(parents=True, exist_ok=True)
    os.environ.update(CMAKE_BUILD_PARALLEL_LEVEL=str(a.jobs), TEMP=str(temp), TMP=str(temp), CCACHE_DIR=str(cache / 'ccache'),
                      SCCACHE_DIR=str(cache / 'sccache'), XDG_CACHE_HOME=str(cache),
                      PYTHONPYCACHEPREFIX=str(cache / 'pycache'))
    if a.repo:
        if not a.checkout_dir:
            p.error('--repo requires --checkout-dir')
        if root.exists():
            p.error('The clone destination must not already exist')
        run(['git', 'clone', '--recursive', '--filter=blob:none', a.repo, root])
    engine = (a.engine or root / 'gbarecomp').resolve()
    ui = (a.ui or root / 'recomp-ui').resolve()
    # CMake binds a build tree to its source directory. Recursive title clones
    # have distinct engine paths even when they pin the same engine commit.
    engine_key = hashlib.sha256(os.path.normcase(str(engine)).encode()).hexdigest()[:12]
    cmake = a.cmake
    flags = []
    if a.mingw_root:
        prefix = a.mingw_root.resolve()
        os.environ['PATH'] = prepend_path(os.environ, prefix / 'bin')['PATH']
        if cmake == 'cmake':
            cmake = prefix / 'bin/cmake.exe'
        flags += cmake_compilers(build=build, bin_dir=prefix / 'bin', cc='gcc.exe', cxx='g++.exe', ninja='ninja.exe')
    flags += [f'-DGBARECOMP_ROOT={engine.as_posix()}', f'-DRECOMP_UI_ROOT={ui.as_posix()}',
              f'-DGBARECOMP_RUNTIME_UI_ROOT={ui.as_posix()}',
              f'-DGBARECOMP_ROM={a.rom.resolve().as_posix()}',
              f'-DGBARECOMP_BUILD_PROFILE={a.profile}',
              f'-DGBARECOMP_EXECUTION_PROFILE={a.execution_profile}',
              f'-DGBARECOMP_HOST_BUILD_DIR={(cache / "host-tools" / a.execution_profile / engine_key).as_posix()}',
              f'-DGBARECOMP_BUILD_JOBS={a.jobs}', f'-DPython3_EXECUTABLE={sys.executable}', '-DGBARECOMP_BUILD_ORACLE=OFF']
    if a.bios:
        flags += [f'-DGBARECOMP_BIOS={a.bios.resolve().as_posix()}']
    run(configure_command(cmake, root, build, [*flags, *a.cmake_arg], config=configuration(a.profile)))
    run(build_command(cmake, build, a.target, jobs=a.jobs))


if __name__ == '__main__':
    main()
