#!/usr/bin/env python3
"""Build a pinned standalone game from its original image and title metadata."""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path, PureWindowsPath
import shutil
import subprocess
import sys
from require_release import cmake_enabled, read_cache

HLE_FLAGS = [f"-DGBARECOMP_{name}_IMPLEMENTATION=HLE" for name in
             ("BIOS", "DMA_RAM", "SCANLINE", "HD_SAMPLER", "MEMORY", "PRESENTATION")]


def resolve_release_version(meta, override=None, required=False):
    value = override or meta.get("version")
    if not value:
        if required:
            raise ValueError("Supply --version or declare version in release.json before packaging")
        return None
    if not isinstance(value, str) or not re.fullmatch(r"\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?", value):
        raise ValueError("Release version must look like X.Y.Z or X.Y.Z-prerelease")
    return value


def verify(path, expected):
    if hashlib.sha1(path.read_bytes()).hexdigest() != expected:
        raise ValueError(f"Input SHA-1 mismatch: {path}")


def source_fingerprint(path, label):
    """Keep title pin-only merges reusable; dependency contents are bound separately."""
    if label != "title":
        return subprocess.check_output(["git", "rev-parse", "HEAD^{tree}"], cwd=path, text=True).strip()
    rows = subprocess.check_output(["git", "ls-tree", "-rz", "HEAD"], cwd=path).split(b"\0")
    rows = [row for row in rows if row and row.split(b"\t", 1)[1] not in (b"gbarecomp", b"recomp-ui")]
    return hashlib.sha256(b"\0".join(rows)).hexdigest()


def clean_source(path):
    dirty = subprocess.check_output(["git", "status", "--porcelain", "--untracked-files=all",
                                     "--ignore-submodules=none"], cwd=path, text=True).strip()
    if dirty:
        raise ValueError(f"Compiled player source must be clean: {path}\n{dirty}")


def stage_relative_files(root, destination, files, label):
    """Copy declared files/directories while keeping both ends within their roots."""
    root, destination = root.resolve(), destination.resolve()
    for source_value, target_value in files.items():
        relative = []
        for value in (source_value, target_value):
            if not isinstance(value, str) or not value:
                raise ValueError(f"{label} paths must be nonempty relative paths")
            path = Path(value.replace("\\", "/"))
            if path.is_absolute() or PureWindowsPath(value).drive or path == Path(".") or ".." in path.parts:
                raise ValueError(f"{label} paths must stay within their source and destination roots")
            relative.append(path)
        source = root / relative[0]
        target = destination / relative[1]
        def linked(path):
            return path.is_symlink() or getattr(path, "is_junction", lambda: False)()
        if (linked(source) or not source.resolve().is_relative_to(root) or
                not target.resolve().is_relative_to(destination)):
            raise ValueError(f"{label} paths must stay within their source and destination roots")
        if not source.exists():
            raise ValueError(f"Missing {label} input: {source_value}")
        if source.is_dir():
            if target.resolve().is_relative_to(source.resolve()):
                raise ValueError(f"{label} cannot copy a directory into itself: {source_value}")
            if any(linked(path) for path in source.rglob("*")):
                raise ValueError(f"{label} directories must not contain symbolic links: {source_value}")
            shutil.copytree(source, target, dirs_exist_ok=True)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, target)


def stage_runtime_files(root, destination, meta):
    """Stage explicitly declared, title-owned runtime data without a private pipeline."""
    files = meta.get("runtime_files", [])
    if not isinstance(files, list) or any(not isinstance(value, str) for value in files):
        raise ValueError("runtime_files must be a list of title-relative paths")
    stage_relative_files(root, destination, {value: value for value in files}, "runtime_files")


def pinned_source(root, module, path, staged=False):
    if staged:
        rows = subprocess.check_output(["git", "ls-files", "--stage", "--", module], cwd=root, text=True).splitlines()
        if len(rows) != 1:
            raise ValueError(f"{module} must have one resolved index gitlink")
        fields = rows[0].split(maxsplit=3)
        if len(fields) != 4 or fields[0] != "160000" or fields[2] != "0":
            raise ValueError(f"{module} must be an index gitlink at stage 0")
        expected = fields[1]
    else:
        expected = subprocess.check_output(["git", "ls-tree", "HEAD", module], cwd=root, text=True).split()[2]
    actual = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=path, text=True).strip()
    if expected != actual:
        raise ValueError(f"{module} must use pinned commit {expected}, got {actual}")
    if staged:
        dirty = subprocess.check_output(["git", "status", "--porcelain", "--untracked-files=all",
                                         "--ignore-submodules=none"], cwd=path, text=True).strip()
        if dirty:
            raise ValueError(f"{module} source must be clean for an index-pin preview: {dirty}")
    return actual


def generation_inputs(variant, supplied):
    wanted = variant.get("generation_inputs", {})
    if not isinstance(wanted, dict):
        raise ValueError("generation_inputs must map input keys to CMake cache variable names")
    if supplied.keys() - wanted.keys():
        raise ValueError("Unknown generation input: " + ", ".join(sorted(supplied.keys() - wanted.keys())))
    result = []
    for key, variable in wanted.items():
        if not isinstance(key, str) or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", key):
            raise ValueError("Invalid generation input key")
        if not isinstance(variable, str) or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", variable):
            raise ValueError("Invalid generation input CMake cache variable")
        if key not in supplied:
            raise ValueError(f"Missing required generation input: --generation-input {key}=<path>")
        path = Path(supplied[key]).resolve()
        if not path.is_file():
            raise ValueError(f"Missing generation input {key}: {path}")
        result.append(f"-D{variable}:FILEPATH={path.as_posix()}")
    return result


def commands(root, meta, args):
    variant = meta["variants"][args.variant]
    target = variant.get("target", meta["target"])
    build = args.build_dir.resolve()
    generated = build / "generated" / target
    if args.generated_dir and args.generated_dir.resolve() != generated:
        raise ValueError(f"CMake now owns generation in {generated}; remove --generated-dir or use that exact path")
    engine, ui = args.engine.resolve(), args.ui.resolve()
    extra_inputs = generation_inputs(variant, args.generation_inputs)
    script = variant.get("generation_script")
    if script:
        script = (root / script).resolve()
        if not script.is_relative_to(root) or not script.is_file():
            raise ValueError("generation_script must be a committed title script inside the project")
        relative = script.relative_to(root).as_posix()
        tracking = ["git", "ls-files", "--error-unmatch", "--", relative] if args.staged_pins else ["git", "ls-tree", "HEAD", "--", relative]
        tracked = subprocess.run(tracking, cwd=root, capture_output=True, text=True)
        if tracked.returncode or not tracked.stdout.strip():
            raise ValueError("generation_script must be tracked in the selected title source: " + relative)
    common = ["-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DGBARECOMP_BUILD_ORACLE=OFF",
              f"-DGBARECOMP_BUILD_PROFILE={args.profile}",
              "-DGBARECOMP_EXECUTION_PROFILE=hle", *HLE_FLAGS]
    if args.mingw_root:
        prefix = args.mingw_root.resolve()
        common += [f"-DCMAKE_C_COMPILER={(prefix/'bin/cc.exe').as_posix()}",
                   f"-DCMAKE_CXX_COMPILER={(prefix/'bin/c++.exe').as_posix()}",
                   f"-DCMAKE_MAKE_PROGRAM={(prefix/'bin/ninja.exe').as_posix()}",
                   f"-DSDL2_INCLUDE_DIR={(prefix/'include/SDL2').as_posix()}",
                   f"-DSDL2_LIBRARY={(prefix/'lib/libSDL2.dll.a').as_posix()}"]
    flags = [f"-DGBARECOMP_ROOT={engine.as_posix()}", f"-DRECOMP_UI_ROOT={ui.as_posix()}",
             f"-DGBARECOMP_RUNTIME_UI_ROOT={ui.as_posix()}",
             f"-DGBARECOMP_ROM={args.rom.resolve().as_posix()}",
             f"-DGBARECOMP_BIOS={args.bios.resolve().as_posix()}",
             f"-DGBA_GAME_VARIANT={args.variant}", f"-DGBARECOMP_BUILD_JOBS={args.jobs}",
             f"-DPython3_EXECUTABLE={sys.executable}", "-DRECOMP_UI_ENABLE_MODS=ON", *extra_inputs]
    if args.producer:
        if not args.producer.is_file():
            raise ValueError(f"Missing recompiler: {args.producer}")
        flags.append(f"-DGBARECOMP_RECOMPILER={args.producer.resolve().as_posix()}")
    flags += [f"-D{key}={value}" for key, value in variant.get("cmake", {}).items()]
    if args.version:
        flags.append(f"-DGBARECOMP_GAME_VERSION={args.version}")
    flags += args.cmake_arg
    if args.staged_pins:
        source_paths = {"GBARECOMP_ROOT": engine, "RECOMP_UI_ROOT": ui,
                        "GBARECOMP_RUNTIME_UI_ROOT": ui}
        for index, flag in enumerate(flags):
            definition = flag[2:] if flag.startswith("-D") else ""
            if flag == "-D" and index + 1 < len(flags):
                definition = flags[index + 1]
            key, separator, value = definition.partition("=")
            key = key.split(":", 1)[0]
            if separator and key == "GBARECOMP_BUILD_PROFILE" and value != "quick":
                raise ValueError("--staged-pins cannot override the quick build profile")
            if separator and key in source_paths and Path(value).resolve() != source_paths[key]:
                raise ValueError(f"--staged-pins cannot override the verified {key}")
    plan = [[args.cmake, "-S", root, "-B", build, *common, *flags]]
    if args.package:
        plan.append([sys.executable, Path(__file__).with_name("require_release.py"),
                     "--build-dir", build])
    elif args.staged_pins:
        plan.append([sys.executable, Path(__file__).with_name("require_release.py"),
                     "--build-dir", build, "--quick"])
    plan.append([args.cmake, "--build", build, "--target", target, "--parallel", args.jobs])
    return [[str(part) for part in command] for command in plan]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, required=True)
    parser.add_argument("--rom", type=Path, required=True)
    parser.add_argument("--bios", type=Path, required=True)
    parser.add_argument("--engine", type=Path)
    parser.add_argument("--ui", type=Path)
    parser.add_argument("--producer", type=Path, help="Reuse a recompiler built from the pinned engine")
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--generated-dir", type=Path,
                        help="Compatibility option: only <build>/generated/<target> is supported")
    parser.add_argument("--variant")
    parser.add_argument("--usa", action="store_true", help="Compatibility alias for --variant usa")
    parser.add_argument("--skip-regen", action="store_true",
                        help="Compatibility no-op: CMake's content cache reuses unchanged generation")
    parser.add_argument("--generation-input", action="append", default=[], metavar="KEY=PATH",
                        help="Explicit input mapped to a CMake cache variable by title metadata")
    parser.add_argument("--staged-pins", action="store_true",
                        help="Quick preview only: validate clean engine/UI sources against index gitlinks")
    parser.add_argument("--package", action="store_true")
    parser.add_argument("--profile", choices=("quick", "release"),
                        help="Default: release when packaging, otherwise quick")
    parser.add_argument("--version", help="Release version override; otherwise use release.json")
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=2)
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("--mingw-root", type=Path,
                        default=Path(os.environ.get("MINGW_PREFIX", "C:/msys64/mingw64")) if os.name == "nt" else None)
    parser.add_argument("--cmake-arg", action="append", default=[])
    parser.add_argument("--plan", action="store_true", help="Validate inputs and print commands without running them")
    args = parser.parse_args(argv)
    args.profile = args.profile or ("release" if args.package else "quick")
    if args.staged_pins and (args.package or args.profile != "quick"):
        parser.error("--staged-pins is only for quick, unpackaged preview builds")
    if args.package and args.profile != "release":
        parser.error("Packaging requires --profile release; quick builds are for iteration and review")
    root = args.project_root.resolve()
    meta = json.loads((root / "release.json").read_text())
    try:
        args.generation_inputs = {}
        for value in args.generation_input:
            key, separator, path = value.partition("=")
            if not separator or not key or not path:
                raise ValueError("--generation-input must be KEY=PATH")
            if key in args.generation_inputs:
                raise ValueError(f"Duplicate generation input: {key}")
            args.generation_inputs[key] = path
        if args.package or args.version:
            args.version = resolve_release_version(meta, args.version, required=args.package)
    except ValueError as error:
        parser.error(str(error))
    args.variant = "usa" if args.usa else args.variant or meta["default_variant"]
    if args.variant not in meta["variants"]:
        parser.error(f"Unsupported variant: {args.variant}")
    args.engine = (args.engine or root / "gbarecomp").resolve()
    args.ui = (args.ui or root / "recomp-ui").resolve()
    args.build_dir = args.build_dir or root / f'build-{"windows" if os.name == "nt" else "linux"}-{args.variant}'
    if args.mingw_root:
        os.environ["PATH"] = str(args.mingw_root / "bin") + os.pathsep + os.environ["PATH"]
        if args.cmake == "cmake":
            args.cmake = str(args.mingw_root / "bin/cmake.exe")
    for path in (args.engine / "CMakeLists.txt", args.ui / "recomp_ui.cmake"):
        if not path.is_file():
            parser.error(f"Missing submodule: {path}; initialize pinned submodules first")
    try:
        pins = {module: pinned_source(root, module, path, staged=args.staged_pins)
                for module, path in (("gbarecomp", args.engine), ("recomp-ui", args.ui))}
        verify(args.rom, meta["variants"][args.variant]["rom_sha1"])
        verify(args.bios, "300c20df6731a33952ded8c436f7f186d25d3492")
        plan = commands(root, meta, args)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if args.plan:
        print(json.dumps({"pins": pins, "pin_source": "index" if args.staged_pins else "HEAD",
                          "variant": args.variant, "commands": plan}, indent=2))
        return
    source_paths = {"title": root, "engine": args.engine, "ui": args.ui}
    try:
        for path in source_paths.values():
            clean_source(path)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    built_sources = {
        label: {"commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=path, text=True).strip(),
                "tree": subprocess.check_output(["git", "rev-parse", "HEAD^{tree}"], cwd=path, text=True).strip(),
                "content": source_fingerprint(path, label)}
        for label, path in source_paths.items()}
    args.build_dir.mkdir(parents=True, exist_ok=True)
    for command in plan:
        print("+", *command, flush=True)
        subprocess.run(command, cwd=root, check=True)
    try:
        stage_runtime_files(root, args.build_dir, meta)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    config = meta["variants"][args.variant]["config"]
    (args.build_dir / config).parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(root / config, args.build_dir / config)
    for label, path in source_paths.items():
        clean_source(path)
        actual = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=path, text=True).strip()
        if actual != built_sources[label]["commit"]:
            parser.error("Source changed during compilation: " + label)
    target = meta["variants"][args.variant].get("target", meta["target"])
    executable = args.build_dir / (target + (".exe" if os.name == "nt" else ""))
    with executable.open("rb") as stream:
        executable_sha256 = hashlib.file_digest(stream, "sha256").hexdigest()
    private_review = cmake_enabled(read_cache(args.build_dir), "GBARECOMP_PRIVATE_REVIEW")
    receipt = {"schema": 1, "variant": args.variant, "profile": args.profile,
               "private_review": private_review,
               "sources": built_sources, "executable": executable.name,
               "executable_sha256": executable_sha256}
    temporary = args.build_dir / "compiled-player.tmp"
    temporary.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    temporary.replace(args.build_dir / "compiled-player.json")
    if args.package:
        package_command = [sys.executable, str(Path(__file__).with_name("consumer_package.py")),
                        "--project-root", str(root), "--build-dir", str(args.build_dir),
                        "--variant", args.variant, "--engine", str(args.engine), "--ui", str(args.ui)]
        if args.version:
            package_command += ["--version", args.version]
        subprocess.run(package_command, cwd=root, check=True)


if __name__ == "__main__":
    main()
