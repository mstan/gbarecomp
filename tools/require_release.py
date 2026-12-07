#!/usr/bin/env python3
"""Check a configured build before packaging or running qa-stop qualification."""
import argparse
from pathlib import Path
import re


def read_cache(build_dir):
    """Read recorded CMake values, accepting every CMake cache entry type."""
    path = Path(build_dir) / "CMakeCache.txt"
    values = {}
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        if line.startswith(("#", "//")):
            continue
        match = re.fullmatch(r"([^:=]+):[^=]+=(.*)", line)
        if match:
            key, value = match.group(1), match.group(2).strip()
            if key in values and values[key] != value:
                raise ValueError(f"Conflicting {key} entries in {path}")
            values[key] = value
    return values


def cmake_enabled(values, key):
    value = values.get(key, "OFF").upper()
    return value not in ("", "0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND") and not value.endswith("-NOTFOUND")


def require_values(build_dir, expected, purpose, values=None):
    if values is None:
        values = read_cache(build_dir)
    for key, value in expected:
        actual = values.get(key)
        if actual != value:
            raise ValueError(
                f"Refusing {purpose}: {key} must be {value} "
                f"(recorded {actual if actual is not None else 'missing'}).")
    return values


def require_release(build_dir, *, allow_private_review=False):
    """Require release/HLE, with the explicit established Android picture path."""
    values = require_values(build_dir, (
        ("GBARECOMP_BUILD_PROFILE", "release"),
        ("GBARECOMP_EXECUTION_PROFILE", "hle"),
        ("GBARECOMP_DEBUG_RINGS", "OFF"),
        ("CMAKE_BUILD_TYPE", "Release"),
    ), "packaging")
    if values.get("GBARECOMP_PRIVATE_REVIEW", "OFF") != "OFF" and not allow_private_review:
        raise ValueError("Private review controls cannot be packaged as a player release")
    if values.get("GBARECOMP_PICTURE_BACKEND") == "android-legacy":
        # This exception is target-derived by the engine profile. It does not
        # permit desktop software rendering or switch CPU/audio/memory to LLE.
        return require_values(build_dir, (
            ("GBARECOMP_TARGET_PLATFORM", "android"),
            ("GBARECOMP_ANDROID_GRAPHICS", "legacy"),
            ("GBARECOMP_PICTURE_BACKEND", "android-legacy"),
            ("GBARECOMP_NATIVE_DRAW_JOBS", "OFF"),
            ("GBARECOMP_GPU_HD_EXPERIMENT", "OFF"),
            ("GBARECOMP_DEFERRED_HD_EXPERIMENT", "OFF"),
            ("GBARECOMP_BIOS_IMPLEMENTATION", "HLE"),
            ("GBARECOMP_CPU_TIMING_IMPLEMENTATION", "HLE"),
            ("GBARECOMP_DMA_RAM_IMPLEMENTATION", "HLE"),
            ("GBARECOMP_MEMORY_IMPLEMENTATION", "HLE"),
            ("GBARECOMP_MP2K_IMPLEMENTATION", "HLE"),
            ("GBARECOMP_PRESENTATION_IMPLEMENTATION", "HLE"),
            ("GBARECOMP_SCANLINE_IMPLEMENTATION", "HLE"),
            ("GBARECOMP_HD_SAMPLER_IMPLEMENTATION", "HLE"),
        ), "Android legacy packaging", values)
    if values.get("GBARECOMP_TARGET_PLATFORM") == "android":
        require_values(build_dir, (
            ("GBARECOMP_ANDROID_GRAPHICS", "native-gpu-experimental"),
        ), "experimental Android GPU packaging", values)
    return require_values(build_dir, (
        ("GBARECOMP_PICTURE_BACKEND", "native-gpu"),
        ("GBARECOMP_NATIVE_DRAW_JOBS", "ON"),
        ("GBARECOMP_GPU_HD_EXPERIMENT", "ON"),
    ), "packaging", values)


def require_qa_stop(build_dir):
    """Reject ordinary player builds as evidence for stop-on-miss QA."""
    return require_values(build_dir, (
        ("GBARECOMP_EXECUTION_PROFILE", "qa-stop"),
    ), "qa-stop qualification")


def require_lle(build_dir):
    """Reject player/native builds as interpreter-reference evidence."""
    return require_values(build_dir, (
        ("GBARECOMP_EXECUTION_PROFILE", "lle"),
        ("GBARECOMP_BIOS_IMPLEMENTATION", "LLE"),
    ), "LLE reference qualification")


def require_quick(build_dir):
    """Keep index-pin previews out of release builds, including cache overrides."""
    return require_values(build_dir, (
        ("GBARECOMP_BUILD_PROFILE", "quick"),
        ("GBARECOMP_DEBUG_RINGS", "ON"),
    ), "quick preview build")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--qa-stop", action="store_true",
                      help="Check a qa-stop build instead of a packaging candidate")
    mode.add_argument("--lle", action="store_true",
                      help="Check a named LLE reference build instead of packaging")
    mode.add_argument("--quick", action="store_true",
                      help="Check a quick preview build instead of packaging")
    args = parser.parse_args()
    try:
        checker = (require_qa_stop if args.qa_stop else require_lle if args.lle
                   else require_quick if args.quick else require_release)
        values = checker(args.build_dir)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    selection = ""
    if not (args.qa_stop or args.lle or args.quick):
        selection = "; picture=" + values["GBARECOMP_PICTURE_BACKEND"]
        if values.get("GBARECOMP_TARGET_PLATFORM") == "android":
            selection += "; android_graphics=" + values["GBARECOMP_ANDROID_GRAPHICS"]
    print(("qa-stop" if args.qa_stop else "lle" if args.lle else
           "quick" if args.quick else "release") + " profile verified" + selection)


if __name__ == "__main__":
    main()
