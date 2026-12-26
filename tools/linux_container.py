#!/usr/bin/env python3
"""Build a title's Linux release in the pinned release container.

    python gbarecomp/tools/linux_container.py --title . --work <directory> \\
        --rom original.gba --bios gba_bios.bin [--ccache <directory>] \\
        [-- <more tools/consumer_build.py arguments>]

Runs tools/consumer_build.py --package, the command that also makes Windows
packages, and leaves the AppImage in <work>/release. The tools and container
recipe come from the engine checkout that holds this script; the title and its
pinned engine and launcher come from --title. With --shell the words after --
are a command to run instead.

    /work/title     the title checkout with its submodules
    /work/out       --work: the build tree, SDL and the packages
    /work/packager  this engine checkout, when it is not the title's submodule
    /release-input  the cartridge and BIOS images, read only
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys

ENGINE = Path(__file__).resolve().parents[1]
IMAGE = "gba-linux-release:ubuntu22.04"
RECIPE = "packaging/linux/release.Dockerfile"
INPUT = "/release-input"


def image_command(image):
    return ["docker", "build", "-t", image, "-f", str(ENGINE / RECIPE), str(ENGINE)]


def mount(source, target, read_only=False):
    # --mount, unlike -v, refuses a missing source instead of creating it.
    if "," in str(source):
        raise ValueError(f"Docker cannot mount a path with a comma: {source}")
    value = f"type=bind,source={Path(source).resolve()},target={target}"
    return ["--mount", value + (",readonly" if read_only else "")]


def run_command(args, words):
    title = args.title.resolve()
    if not (title / "release.json").is_file():
        raise ValueError(f"Not a title checkout with release.json: {title}")
    if not (title / ".git").is_dir():
        raise ValueError("Use a normal clone of the title: a git worktree names a directory outside the container")
    if not (title / "gbarecomp/CMakeLists.txt").is_file():
        raise ValueError("The title has no engine: git submodule update --init --recursive")
    command = ["docker", "run", "--rm", "--init", "--workdir", "/work/out",
               *mount(title, "/work/title"), *mount(args.work, "/work/out"),
               "--env", "HOME=/work/out/home", "--env", "PYTHONDONTWRITEBYTECODE=1",
               # The mounted checkouts belong to the host's user.
               "--env", "GIT_CONFIG_COUNT=1", "--env", "GIT_CONFIG_KEY_0=safe.directory",
               "--env", "GIT_CONFIG_VALUE_0=*"]
    if ENGINE == title / "gbarecomp":
        packager = "/work/title/gbarecomp"
    else:
        if not (ENGINE / ".git").is_dir():
            raise ValueError(f"The packaging tools need a normal engine clone, or the title's own submodule: {ENGINE}")
        packager = "/work/packager"
        command += mount(ENGINE, packager, True)
    if args.name:
        command += ["--name", args.name]
    if hasattr(os, "getuid"):
        command += ["--user", f"{os.getuid()}:{os.getgid()}"]
    if args.ccache:
        command += [*mount(args.ccache, "/ccache"), "--env", "CCACHE_DIR=/ccache",
                    "--env", "CMAKE_C_COMPILER_LAUNCHER=ccache", "--env", "CMAKE_CXX_COMPILER_LAUNCHER=ccache"]
    for path, name in ((args.rom, "original.gba"), (args.bios, "gba_bios.bin")):
        if path:
            command += mount(path, f"{INPUT}/{name}", True)
    command += [args.image, "sh", f"{packager}/packaging/linux/release-env.sh",
                "/work/title/gbarecomp/platform/android/third_party/SDL", "/work/out/deps"]
    if args.shell:
        return [*command, *words]
    if not args.rom or not args.bios:
        raise ValueError("A release build needs the original --rom and --bios images; neither is packaged")
    return [*command, "python3.11", f"{packager}/tools/consumer_build.py", "--project-root", "/work/title",
            "--rom", f"{INPUT}/original.gba", "--bios", f"{INPUT}/gba_bios.bin",
            "--build-dir", "/work/out/build", "--package", "--out-dir", "/work/out/release", *words]


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    words = []
    if "--" in argv:
        at = argv.index("--")
        argv, words = argv[:at], argv[at + 1:]
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--title", type=Path, required=True, help="Title checkout with its submodules")
    parser.add_argument("--work", type=Path, required=True, help="Host directory for everything the build writes")
    parser.add_argument("--rom", type=Path)
    parser.add_argument("--bios", type=Path)
    parser.add_argument("--ccache", type=Path, help="Persistent compiler cache directory")
    parser.add_argument("--image", default=IMAGE)
    parser.add_argument("--name", help="Container name")
    parser.add_argument("--shell", action="store_true")
    args = parser.parse_args(argv)
    if args.shell and not words:
        parser.error("Give the --shell command after --")
    for path in filter(None, (args.work, args.ccache)):
        if path.resolve().drive.upper() == "C:":
            parser.error(f"Choose a non-system drive: {path}")
        path.mkdir(parents=True, exist_ok=True)
    (args.work / "home").mkdir(exist_ok=True)
    try:
        command = run_command(args, words)
    except ValueError as error:
        parser.error(str(error))
    if subprocess.run(["docker", "image", "inspect", args.image], stdout=subprocess.DEVNULL,
                      stderr=subprocess.DEVNULL).returncode:
        subprocess.run(image_command(args.image), check=True)
    print("[container] " + subprocess.list2cmdline(command), flush=True)
    return subprocess.run(command).returncode


if __name__ == "__main__":
    sys.exit(main())
