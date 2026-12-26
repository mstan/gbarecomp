#!/usr/bin/env python3
"""Collect notices for the dependencies actually included in a desktop package."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parent))
import linux_package

CORE_NAMES = ("audio", "diagnostics", "input", "mod", "persistence", "presentation")
TCC_URL = "https://download.savannah.gnu.org/releases/tinycc/tcc-0.9.27.tar.bz2"
TCC_SHA256 = "de23af78fca90ce32dff2dd45b3432b2334740bb9bb7b05bf60fdbfc396ceb9c"
# Committed upstream texts (byte-exact, sources and SHA-256 in catalog.json) for
# code compiled into bundled binaries and for bundled fonts and images.
NOTICE_ROOT = Path(__file__).resolve().parent / "notices"
# DLLs taken from the MinGW toolchain's bin directory, by the MSYS2 package whose
# share/licenses folder carries their notice.
MINGW_DLL_PACKAGES = {
    "sdl2.dll": "SDL2", "libgcc_s_seh-1.dll": "gcc-libs", "libstdc++-6.dll": "gcc-libs",
    "libwinpthread-1.dll": "libwinpthread", "zlib1.dll": "zlib", "libegl.dll": "angleproject",
    "libglesv2.dll": "angleproject", "libpng16-16.dll": "libpng", "libbrotlidec.dll": "brotli",
    "libbrotlicommon.dll": "brotli", "libxml2-16.dll": "libxml2",
}
# Codec DLLs of the archive reader; their notices are staged by archive_notices().
ARCHIVE_DLL_NOTICES = {
    "libb2-1.dll": "libb2", "libbz2-1.dll": "bzip2", "libiconv-2.dll": "libiconv",
    "liblzma-5.dll": "xz", "libzstd.dll": "zstd", "liblz4.dll": "libarchive/lz4-LICENSE",
}
ARCHIVE_DLL = re.compile(r"(?:lib)?archive[-\w.]*\.dll", re.IGNORECASE)
# A literal of mingw-w64-crt/crt/pseudo-reloc.c, reached from the crtexe.c and
# crtdll.c startup code that every MinGW-w64 program and DLL links statically.
MINGW_RUNTIME_MARKER = b"Mingw-w64 runtime failure:"
MINGW_RUNTIME_NOTICE = "COPYING.MinGW-w64-runtime.txt"
GNU_LD_MAJOR = 2  # GNU ld records the binutils major version as the PE linker version
FONT_SUFFIXES = {".ttf", ".otf", ".ttc", ".woff", ".woff2"}
FONT_MAGIC = (b"\x00\x01\x00\x00", b"OTTO", b"ttcf", b"wOFF", b"wOF2")


def revision(root):
    return subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()


def source_url(root):
    for remote in ("origin", "mstan"):
        result = subprocess.run(["git", "-C", str(root), "remote", "get-url", remote],
                                text=True, capture_output=True)
        if result.returncode == 0:
            return result.stdout.strip().removesuffix(".git").replace("git@github.com:", "https://github.com/")
    raise RuntimeError(f"Source remote is missing: {root}")


def dependency_sources(engine, ui, *, netplay=False, pixel_filters=False):
    sources = {"gbarecomp": engine / "LICENSE",
               "arm-recomp-core": engine / "external/arm-recomp-core/LICENSE",
               "recomp-ui": ui / "LICENSE",
               "Dear-ImGui": ui / "src/third_party/imgui/LICENSE.txt",
               "launcher-fonts": ui / "assets/common/fonts/NOTICE.md",
               "launcher-images": ui / "assets/common/img/NOTICE.md"}
    # These services are linked by the runtime, regardless of optional netplay.
    for core in CORE_NAMES:
        name = f"recomp-{core}-core"
        sources[name] = engine / "external/shared-cores" / name / "LICENSE"
    if netplay:
        for name in ("recomp-net", "rbengine"):
            sources[name] = engine / "external" / name / "LICENSE"
    if pixel_filters:
        sources["xBR"] = engine / "third_party/xbr/LICENSE"
        sources["ScaleFX"] = engine / "third_party/scalefx/LICENSE"
    return sources


def tinycc_source(archive, output):
    if hashlib.sha256(archive.read_bytes()).hexdigest() != TCC_SHA256:
        raise RuntimeError("TinyCC source archive checksum differs")
    output.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(archive, output / archive.name)
    with tarfile.open(archive) as source:
        license_file = source.extractfile("tcc-0.9.27/COPYING")
        if license_file is None:
            raise RuntimeError("TinyCC source license is missing")
        (output / "COPYING").write_bytes(license_file.read())


def archive_notices(a):
    header = (a.archive_root / 'include/archive.h').read_text(encoding='utf-8')
    if not any(line.split() == ['#define', 'ARCHIVE_VERSION_NUMBER', '3008011'] for line in header.splitlines()):
        raise RuntimeError('The Windows archive notices recipe is pinned to libarchive 3.8.11')
    if not a.mingw:
        raise RuntimeError('--archive-root currently requires the Windows release codec set')
    for package in ('libb2', 'bzip2', 'libiconv', 'xz', 'zlib', 'zstd'):
        shutil.copytree(a.mingw / 'share/licenses' / package,
                        a.output / package, dirs_exist_ok=True)
    archive_out = a.output / 'libarchive'
    archive_out.mkdir(exist_ok=True)
    shutil.copyfile(a.archive_root / 'share/licenses/libarchive/LICENSE', archive_out / 'LICENSE')
    source_cache = a.cache_dir / 'rom-archives'
    source_cache.mkdir(parents=True, exist_ok=True)
    archive_sources = [
        ('libarchive-3.8.11.tar.xz', 'https://github.com/libarchive/libarchive/releases/download/v3.8.11/libarchive-3.8.11.tar.xz',
         'a3dc0872b1b39da34dc18ef1b944f0f11ffd37425d70ae04be679279f1cf43d2'),
        ('libiconv-1.18.tar.gz', 'https://ftp.gnu.org/pub/gnu/libiconv/libiconv-1.18.tar.gz',
         '3b08f5f4f9b4eb82f151a7040bfd6fe6c6fb922efe4b1659c66ea933276965e8'),
        ('lz4-LICENSE', 'https://raw.githubusercontent.com/lz4/lz4/v1.10.0/lib/LICENSE',
         '8b58c446121a109ccf32edc094bba3010a3d85e4ee3702950db55e4d3e87736c'),
    ]
    recipe_url = 'https://raw.githubusercontent.com/msys2/MINGW-packages/f89ccd3564cceff9ed46d778c91f278381393c75/mingw-w64-libiconv/'
    for filename, digest in (
        ('0003-add-cp65001-as-utf8-alias.patch', 'cb2b1cca44c9b9bd11c3bd33997c10d22dff263542275324c88f34b59910ef87'),
        ('0002-fix-cr-for-awk-in-configure.all.patch', '89d5c0f666e50a0186cfb142ba7b77e8fe1ac4d65bdfd9ae14ae8d2f0045a87c'),
        ('fix-pointer-buf.patch', '6b6e2393840f4dc6067587165777b1a07978f4c05247d7c1010a45ad251bbeeb'),
        ('iconv.pc', '56e7ec406bf42eb66b1d972f20d229f7a76ba00c38c7b4403bf348875704baae'),
        ('PKGBUILD', '4d9f62cdcd26dc0e2c1abe9c558239a273dc9668a00948cf3585fae86f3389d2'),
    ):
        archive_sources.append((filename, recipe_url + filename, digest))
    lines = ['# Archive reader and codec source', '',
             'libarchive and its RAR readers use BSD licenses, not proprietary UnRAR.',
             'libiconv is a separate replaceable LGPL DLL; its source and build inputs are included.', '']
    for filename, url, digest in archive_sources:
        cached = source_cache / filename
        if not cached.exists():
            with urllib.request.urlopen(url, timeout=60) as response:
                cached.write_bytes(response.read())
        if hashlib.sha256(cached.read_bytes()).hexdigest() != digest:
            raise RuntimeError(f'Archive dependency source checksum differs: {filename}')
        shutil.copyfile(cached, archive_out / filename)
        lines.append(f'- {filename}: {url} (SHA-256 {digest})')
    (archive_out / 'SOURCES.md').write_text('\n'.join(lines) + '\n', encoding='utf-8')


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(1 << 20):
            result.update(block)
    return result.hexdigest()


def load_catalog():
    return json.loads((NOTICE_ROOT / "catalog.json").read_text(encoding="utf-8"))


def catalog_text(catalog, name):
    """A committed upstream notice text, refused when uncatalogued, absent or changed."""
    record, path = catalog["texts"].get(name), NOTICE_ROOT / name
    if record is None:
        raise RuntimeError(f"notice text {name} is not catalogued")
    if not path.is_file() or digest(path) != record["sha256"]:
        raise RuntimeError(f"catalogued notice text {name} is missing or changed")
    return path


def pe_linker_major(path):
    """MajorLinkerVersion of a PE image, or None for any other file."""
    with path.open("rb") as stream:
        dos = stream.read(64)
        if len(dos) < 64 or not dos.startswith(b"MZ"):
            return None
        stream.seek(int.from_bytes(dos[0x3c:0x40], "little"))
        header = stream.read(27)  # PE signature, COFF header, optional-header magic, linker version
    return header[26] if len(header) == 27 and header.startswith(b"PE\0\0") else None


def contained(path, needles):
    """The byte strings among needles that occur in the file."""
    needles, found, tail = set(needles), set(), b""
    keep = max(map(len, needles), default=1) - 1
    with path.open("rb") as stream:
        while block := stream.read(1 << 22):
            window = tail + block
            found.update(needle for needle in needles - found if needle in window)
            tail = window[len(window) - keep:] if keep else b""
    return found


def marker_bytes(marker):
    return bytes.fromhex(marker["hex"]) if "hex" in marker else marker["text"].encode("utf-8")


def is_font(path):
    if path.suffix.lower() in FONT_SUFFIXES:
        return True
    with path.open("rb") as stream:
        return stream.read(4).startswith(FONT_MAGIC)


def toolchain_package(mingw, relative):
    """The installed MSYS2 package owning a toolchain file, when a pacman database exists."""
    prefix = mingw.resolve()
    database = prefix.parent / "var/lib/pacman/local"
    if not database.is_dir():
        return None
    wanted = f"{prefix.name}/{relative}"
    for entry in sorted(database.iterdir()):
        files = entry / "files"
        if files.is_file() and wanted in files.read_text(encoding="utf-8", errors="replace").splitlines():
            return entry.name
    return None


def notice_plan(args, shipped, output, catalog, tcc):
    """Map every shipped binary, statically linked runtime, font and catalogued image
    to its notice before anything is staged. Anything without one stops packaging."""
    problems, packages, binaries, runtime_users = [], set(), {}, []
    angle, fonts, images, texts, libraries = {}, {}, {}, set(), []
    mingw = getattr(args, "mingw", None)
    archive_root = getattr(args, "archive_root", None)
    programs = {Path(path).as_posix() for path in (getattr(args, "program", None) or ())}

    def same_as(path, candidates):
        return any(candidate.is_file() and digest(candidate) == digest(path) for candidate in candidates)

    def require_texts(names, what):
        for name in names:
            try:
                catalog_text(catalog, name)
                texts.add(name)
            except RuntimeError as error:
                problems.append(f"{what}: {error}")

    for path in sorted(shipped.rglob("*")):
        if not path.is_file() or path.is_relative_to(output):
            continue
        rel, name = path.relative_to(shipped).as_posix(), path.name.lower()
        if is_font(path):
            entry = catalog["fonts"].get(path.name)
            if entry is None or digest(path) != entry["sha256"]:
                problems.append(f"{rel}: font has no reviewed notice mapping (add it to tools/notices/catalog.json)")
            else:
                require_texts(entry["texts"], rel)
                fonts[rel] = entry
            continue
        if path.name in catalog["images"]:
            entry = catalog["images"][path.name]
            if digest(path) != entry["sha256"]:
                problems.append(f"{rel}: differs from the reviewed third-party image of that name")
            else:
                require_texts(entry["texts"], rel)
                images[rel] = entry
            continue
        if linux_package.is_elf(path):
            if args.skip_system:
                continue
            if rel in programs:
                binaries[rel] = "project notices"
            elif rel == linux_package.HQX_MODULE:
                if (shipped / "third-party/hqx/COPYING").is_file():
                    binaries[rel] = "third-party/hqx/COPYING"
                else:
                    problems.append(f"{rel}: HQx module without third-party/hqx/COPYING")
            elif rel.startswith("overlay_toolchain/") and tcc:
                binaries[rel] = "TinyCC"
            elif rel.startswith("lib/"):
                libraries.append(rel)  # attributed from its component record
            else:
                problems.append(f"{rel}: no notice mapping for this binary")
            continue
        linker = pe_linker_major(path)
        if linker is None:
            continue
        if contained(path, [MINGW_RUNTIME_MARKER]):
            runtime_users.append(rel)
        elif linker == GNU_LD_MAJOR:
            problems.append(f"{rel}: GNU-linked binary without a recognised MinGW-w64 runtime")
        if rel in programs:
            binaries[rel] = "project notices"
        elif rel.startswith("overlay_toolchain/"):
            if tcc:
                binaries[rel] = "TinyCC"
            else:
                problems.append(f"{rel}: overlay toolchain binary without the TinyCC compiler and its source")
        elif name == "gbarecomp-hqx.dll":
            if (shipped / "third-party/hqx/COPYING").is_file():
                binaries[rel] = "third-party/hqx/COPYING"
            else:
                problems.append(f"{rel}: HQx module without third-party/hqx/COPYING")
        elif ARCHIVE_DLL.fullmatch(path.name):
            if archive_root and same_as(path, (archive_root / "bin" / path.name, archive_root / "lib" / path.name)):
                binaries[rel] = "libarchive"
            else:
                problems.append(f"{rel}: archive DLL is not the configured libarchive build (--archive-root)")
        elif name in ARCHIVE_DLL_NOTICES or name in MINGW_DLL_PACKAGES:
            notice = ARCHIVE_DLL_NOTICES.get(name) or MINGW_DLL_PACKAGES[name]
            if name in ARCHIVE_DLL_NOTICES and not archive_root:
                problems.append(f"{rel}: archive codec DLL without the archive notices recipe (--archive-root)")
            elif not mingw or not same_as(path, (mingw / "bin" / path.name,)):
                problems.append(f"{rel}: not an unmodified file of the MinGW toolchain (--mingw); "
                                f"its {notice} notice cannot be attributed")
            else:
                binaries[rel] = notice
                if name in MINGW_DLL_PACKAGES:
                    packages.add(notice)
                if notice == "angleproject":
                    angle[rel] = path
        else:
            problems.append(f"{rel}: no notice mapping for this binary")

    if runtime_users:
        if not mingw:
            problems.append(f"MinGW-w64 runtime is linked into {runtime_users[0]} but no MinGW toolchain "
                            "(--mingw) supplies its notice")
        elif not (mingw / "share/licenses/crt" / MINGW_RUNTIME_NOTICE).is_file():
            problems.append(f"MinGW-w64 runtime notice is missing from the toolchain: "
                            f"share/licenses/crt/{MINGW_RUNTIME_NOTICE}")
    for package in sorted(packages):
        if not (mingw / "share/licenses" / package).is_dir():
            problems.append(f"MinGW toolchain notice folder is missing: share/licenses/{package}")

    elf_programs = [rel for rel in binaries if rel in programs and linux_package.is_elf(shipped / rel)]
    if (elf_programs or libraries) and (len(elf_programs) != 1 or not args.build_dir):
        problems.append("Linux packages need one --program and its --build-dir to attribute linked libraries")
    components = {}
    for rel, path in sorted(angle.items()):
        sha = digest(path)
        build = next((entry for entry in catalog["angleproject"]["reviewed_builds"]
                      if entry["file"].lower() == path.name.lower() and entry["sha256"] == sha), None)
        if build is None:
            problems.append(f"{rel}: ANGLE build {sha} has not been reviewed for compiled-in third-party code "
                            "(add its components to tools/notices/catalog.json)")
            continue
        for component, markers in build["evidence"].items():
            wanted = [marker_bytes(marker) for marker in markers]
            found = contained(path, wanted)
            if len(found) != len(set(wanted)):
                problems.append(f"{rel}: evidence for compiled-in {component} is missing")
                continue
            require_texts(catalog["angleproject"]["components"][component]["texts"], f"{rel} {component}")
            components.setdefault(component, []).append(path.name)

    if problems:
        raise RuntimeError("Refusing packaging, notices are incomplete:\n  - " + "\n  - ".join(problems))
    return {"packages": packages, "binaries": binaries, "runtime_users": runtime_users,
            "elf_program": elf_programs[0] if elf_programs else None,
            "angle": components, "fonts": fonts, "images": images, "texts": texts}


def stage_angle_notices(catalog, plan, output):
    angle, base = catalog["angleproject"], output / "angleproject"
    rows, sources = [], []
    for component, libraries in sorted(plan["angle"].items()):
        entry = angle["components"][component]
        for name in entry["texts"]:
            destination = base / "third_party" / name.removeprefix("angleproject/")
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(catalog_text(catalog, name), destination)
            record = catalog["texts"][name]
            excerpt = f", lines {record['lines']}" if "lines" in record else ""
            sources.append(f"- {destination.relative_to(base).as_posix()}: {record['url']}{excerpt} "
                           f"(SHA-256 {record['sha256']})")
        rows.append(f"| {component} | {', '.join(sorted(libraries))} | {entry['license']} | "
                    f"{entry['source']} | {entry['revision']} |")
    lines = ["# Third-party code compiled into the bundled ANGLE libraries", "",
             f"The ANGLE libraries are the unmodified MSYS2 package {angle['package']}",
             f"(recipe: {angle['recipe']}).",
             "ANGLE's own licence is LICENSE in this folder. The components below are compiled",
             "into those libraries; each folder under third_party holds the upstream notice.", "",
             "| Component | Library | Licence | Source | Revision |", "|---|---|---|---|---|", *rows, "",
             "Checked and not compiled in: " + "; ".join(f"{name} ({why})" for name, why in
                                                    angle["not_compiled_in"].items()) + ".", "",
             "Notice texts (byte-exact upstream files; an excerpt names its line range):", *sources]
    (base / "THIRD_PARTY.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


def collect(args):
    engine, ui, output = args.engine.resolve(), args.ui.resolve(), args.output.resolve()
    cache = {}
    if args.build_dir:
        for line in (args.build_dir / "CMakeCache.txt").read_text().splitlines():
            if ":" in line and "=" in line and not line.startswith(("#", "//")):
                key, value = line.split("=", 1)
                cache[key.split(":", 1)[0]] = value
    netplay = cache.get("GBARECOMP_NETPLAY", "OFF") in ("ON", "TRUE", "1")
    pixel_filters = any(cache.get(name, "OFF").upper() in ("ON", "TRUE", "YES", "1")
                        for name in ("GBARECOMP_ENABLE_PIXEL_FILTERS", "GBARECOMP_ENABLE_HQ2X"))
    sources = dependency_sources(engine, ui, netplay=netplay, pixel_filters=pixel_filters)
    if args.dependencies is not None:
        unknown = set(args.dependencies) - sources.keys()
        if unknown:
            raise RuntimeError(f"Unknown or inactive dependencies: {sorted(unknown)}")
        sources = {name: sources[name] for name in args.dependencies}
    # Validate before staging; a missing required notice must fail packaging.
    for name, source in sources.items():
        if not source.is_file():
            raise FileNotFoundError(f"Required {name} notice is missing: {source}")
    shipped = (args.shipped_dir or output.parent).resolve()
    tcc = any((shipped / "overlay_toolchain" / path).is_file()
              for path in ("tcc.exe", "tcc", "tcc/tcc.exe", "tcc/tcc", "bin/tcc.exe", "bin/tcc"))
    catalog = load_catalog()
    plan = notice_plan(args, shipped, output, catalog, tcc)
    linux_components = []
    if plan["elf_program"]:
        try:
            owners, linux_components = linux_package.notices(
                args.build_dir, plan["elf_program"], shipped, output / "linux", catalog_text, catalog)
        except ValueError as error:
            raise RuntimeError(f"Refusing packaging, notices are incomplete: {error}") from error
        plan["binaries"].update(owners)
    output.mkdir(parents=True, exist_ok=True)
    for name, source in sources.items():
        shutil.copyfile(source, output / f"{name}.txt")
    runtime = None
    if args.mingw:
        packages = {"gcc-libs", "libwinpthread", "SDL2"}
        for library, package in (("zlib1.dll", "zlib"), ("libEGL.dll", "angleproject"),
                                 ("libGLESv2.dll", "angleproject"), ("libpng16-16.dll", "libpng"),
                                 ("libbrotlidec.dll", "brotli"), ("libbrotlicommon.dll", "brotli"),
                                 ("libxml2-16.dll", "libxml2")):
            if (shipped / library).is_file():
                packages.add(package)
        for package in sorted(packages | plan["packages"]):
            shutil.copytree(args.mingw / "share/licenses" / package,
                            output / package, dirs_exist_ok=True)
        if plan["runtime_users"]:
            # The CRT startup and support code is linked statically into every
            # MinGW-w64 binary; its licence requires these notices in binary form.
            shutil.copytree(args.mingw / "share/licenses/crt", output / "crt", dirs_exist_ok=True)
            runtime = {"notice": "crt", "binaries": plan["runtime_users"],
                       "toolchain_package": toolchain_package(args.mingw, "share/licenses/crt/" + MINGW_RUNTIME_NOTICE)}
    if plan["angle"]:
        stage_angle_notices(catalog, plan, output)
    for entry in [*plan["fonts"].values(), *plan["images"].values()]:
        for name in entry["texts"]:
            (output / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(catalog_text(catalog, name), output / name)

    if tcc:
        archive = args.tcc_source
        if archive is None:
            archive = args.cache_dir / "tcc-0.9.27.tar.bz2"
            if not archive.exists():
                archive.parent.mkdir(parents=True, exist_ok=True)
                with urllib.request.urlopen(TCC_URL) as response:
                    data = response.read()
                if hashlib.sha256(data).hexdigest() != TCC_SHA256:
                    raise RuntimeError("TinyCC source archive checksum differs")
                archive.write_bytes(data)
        tinycc_source(archive, output / "TinyCC")

    if getattr(args, 'archive_root', None):
        # Includes the pinned LZ4 notice as well as archive/codec source inputs;
        # MinGW does not install a separate share/licenses/lz4 directory.
        archive_notices(args)

    identities = []
    for label, root in (("Title", args.title_root), ("Engine", engine), ("Launcher", ui)):
        if root:
            supplied = getattr(args, ("ui" if label == "Launcher" else label.lower()) + "_source", None)
            supplied_revision = getattr(args, ("ui" if label == "Launcher" else label.lower()) + "_revision", None)
            url = getattr(args, "title_url", None) if label == "Title" else None
            if supplied:
                match = re.fullmatch(r"(https://github\.com/[^/]+/[^/]+)/tree/([0-9a-f]{40})", supplied)
                if not match: raise RuntimeError("Source URL must identify an exact public Git commit")
                url, supplied_revision = match.groups()
            head = supplied_revision or revision(root)
            if len(head) != 40 or any(c not in "0123456789abcdef" for c in head):
                raise RuntimeError("Source identity must be a full Git revision")
            identities.append({"component": label, "repository": url or source_url(root), "commit": head})
    for name, source in sources.items():
        if name.startswith("recomp-") and name.endswith("-core") or name in ("arm-recomp-core", "recomp-net", "rbengine"):
            root = source.parent
            identities.append({"component": name, "repository": source_url(root), "commit": revision(root)})
    lines = ["# Source identities", "",
             "Supply your own original game image to regenerate the game corpus.", ""]
    lines.extend(f'- {entry["component"]}: {entry["repository"]}/tree/{entry["commit"]}' for entry in identities)
    if tcc:
        lines.extend(("", f"TinyCC 0.9.27 source: TinyCC/tcc-0.9.27.tar.bz2; upstream: {TCC_URL}",
                      f"TinyCC source SHA256: {TCC_SHA256}"))
    if linux_components:
        lines.extend(("", "Libraries and toolchain code in the Linux package; licence texts are in linux/:"))
        lines.extend(f'- {entry["name"]} {entry["version"]} ({entry["license"]}): {entry["source"]}'
                     for entry in linux_components)
    (output / "SOURCES.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    staged_texts = sorted(plan["texts"])
    notices = [{"path": (f"angleproject/third_party/{name.removeprefix('angleproject/')}"
                         if name.startswith("angleproject/") else name),
                **catalog["texts"][name]} for name in staged_texts]
    receipt = {"dependencies": sorted(sources), "sources": identities, "tinycc_source_included": tcc,
               "binary_notices": plan["binaries"], "third_party_notices": notices}
    if linux_components:
        receipt["linux_components"] = linux_components
    if runtime:
        receipt["static_runtimes"] = {"MinGW-w64-runtime": runtime}
    (output / "dependencies.json").write_text(json.dumps(receipt, indent=2) + "\n")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("engine", "ui", "output"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--title-root", type=Path)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--shipped-dir", type=Path)
    parser.add_argument("--mingw", type=Path)
    parser.add_argument("--dependencies", nargs="+")
    parser.add_argument("--tcc-source", type=Path)
    parser.add_argument("--archive-root", type=Path)
    parser.add_argument("--program", action="append", default=[],
                        help="Shipped-relative binary built from the project sources listed above")
    parser.add_argument("--title-url")
    for label in ("title", "engine", "ui"):
        parser.add_argument(f"--{label}-revision")
        parser.add_argument(f"--{label}-source")
    parser.add_argument("--cache-dir", type=Path,
                        default=Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "gbarecomp-sources")
    parser.add_argument("--skip-system", action="store_true", help="For a notice set without desktop binaries")
    collect(parser.parse_args(argv))


if __name__ == "__main__":
    main()
