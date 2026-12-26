"""Linux side of the shared packager: libraries, notices and the AppImage.

consumer_package.py stages one player folder for every system. Here that
folder is completed with the libraries the program needs, checked against the
oldest supported system, and written as an AppImage. Nothing is guessed: every
library in the package, and every static library linked into the program, needs
a component record from the release image (docs/LINUX_RELEASE.md).
"""
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import subprocess
import urllib.request

MAGIC = b"\x7fELF"
# Ubuntu 22.04, the oldest supported system.
FLOOR = {"GLIBC": (2, 35), "GLIBCXX": (3, 4, 30), "CXXABI": (1, 3, 13), "GCC": (12, 0, 0)}
# Present on every desktop Linux system. The C++ and GCC runtimes stay with the
# system: a graphics driver loaded into the game may need newer ones than ours.
SYSTEM_LIBRARIES = {
    "ld-linux-x86-64.so.2", "libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1",
    "libgcc_s.so.1", "libstdc++.so.6", "libGL.so.1", "libOpenGL.so.0", "libEGL.so.1", "libGLX.so.0",
}
SYSTEM_LINK_FLAGS = {"-lm", "-ldl", "-lpthread", "-lrt", "-pthread"}
# consumer_build.py links release programs with this run path. AppRun exports
# no library path: the system programs that the launcher starts (file dialogs,
# curl) must not load the packaged libraries.
RUNPATH = "$ORIGIN/lib"
HQX_MODULE = "gbarecomp-hqx.so"
RECORDS = "share/recomp-release/components"
# Code the GCC driver links into every program: C start-up objects, the static
# part of the C library and the GCC support library, plus C++ header code.
ALWAYS_LINKED = ("crt1.o", "crtbeginS.o", "libc_nonshared.a", "libgcc.a", "libstdc++.a")
# A fixed release, never "continuous", which is rebuilt in place. The AppImage
# runtime becomes part of the package, so its pin and notices are in
# tools/notices/catalog.json.
APPIMAGETOOL = ("appimagetool-x86_64.AppImage",
                "https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage",
                "ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0")
DOCUMENTS = ("README.md", "LICENSE", "PERMISSIONS.md")


def sha256(path):
    result = hashlib.sha256()
    with Path(path).open("rb") as stream:
        while block := stream.read(1 << 20):
            result.update(block)
    return result.hexdigest()


def is_elf(path):
    with Path(path).open("rb") as stream:
        return stream.read(4) == MAGIC


def contents(root):
    """{relative name: path} of a folder that may hold regular files only."""
    result = {}
    for path in sorted(Path(root).rglob("*")):
        if path.is_symlink():
            raise ValueError(f"Release packages hold no links: {path}")
        if path.is_file():
            result[path.relative_to(root).as_posix()] = path
    return result


def dynamic(path, objdump="objdump"):
    """(needed libraries, run paths, required symbol versions) of one ELF file."""
    report = subprocess.check_output([objdump, "-p", str(path)], text=True, errors="replace",
                                     env={**os.environ, "LC_ALL": "C"})
    needed = re.findall(r"^\s*NEEDED\s+(\S+)", report, re.MULTILINE)
    paths = [part for value in re.findall(r"^\s*(?:RUNPATH|RPATH)\s+(\S*)", report, re.MULTILINE)
             for part in value.split(":")]
    # "Version References" rows: hash, flags, index, name. A library's own
    # version definitions have another shape and are not requirements.
    versions = re.findall(r"^\s*0x[0-9a-f]+\s+0x[0-9a-f]+\s+\d+\s+(\S+)", report, re.MULTILINE)
    return needed, paths, versions


def check_dependencies(files, inspect=dynamic):
    """Check every ELF file against the staged files only.

    Each needed library is a system library, or is staged where the program's
    own relative run path looks. Returns the highest required version of each
    symbol version family.
    """
    problems, highest = [], {}
    for name, path in sorted(files.items()):
        if not is_elf(path):
            continue
        needed, paths, versions = inspect(path)
        folder, searched = PurePosixPath(name).parent, []
        for entry in paths:
            if entry != "$ORIGIN" and not re.fullmatch(r"\$ORIGIN(/(?!\.\.?(/|$))[^/]+)+", entry):
                problems.append(f'{name} has a run path outside the package: {entry or "(empty)"}')
                continue
            searched.append(folder / entry.removeprefix("$ORIGIN").lstrip("/"))
        for library in needed:
            if library not in SYSTEM_LIBRARIES and not any((place / library).as_posix() in files
                                                           for place in searched):
                problems.append(f"{name} needs {library}")
        for version in versions:
            family, _, number = version.partition("_")
            if family not in FLOOR or not re.fullmatch(r"\d+(\.\d+)*", number):
                continue
            value = tuple(map(int, number.split(".")))
            highest[family] = max(highest.get(family, ()), value)
            if value > FLOOR[family]:
                problems.append(f"{name} needs {version}, newer than the supported "
                                f'{family}_{".".join(map(str, FLOOR[family]))}')
    if problems:
        raise ValueError("Linux package does not run on its own: " + "; ".join(sorted(set(problems))))
    return {family: ".".join(map(str, value)) for family, value in sorted(highest.items())}


def linked_inputs(build, target):
    """Libraries outside the build tree on the recorded Ninja link line of target."""
    build, record = Path(build).resolve(), Path(build) / "build.ninja"
    if not record.is_file():
        raise ValueError(f"Linux packaging needs the Ninja build record: {record}")
    libraries, found, inside = [], False, False
    with record.open(encoding="utf-8") as stream:
        for line in stream:
            if line.startswith("build "):
                outputs, _, rule = line[len("build "):].partition(": ")
                inside = outputs.split(" |")[0].strip() == target and "_LINKER_" in rule.split(" ")[0]
                found |= inside
            elif inside and line.strip().startswith("LINK_LIBRARIES = "):
                libraries = shlex.split(line.split(" = ", 1)[1].replace("$:", ":").replace("$ ", " "))
    if not found:
        raise ValueError(f"The build record has no link step for {target}: {record}")
    result = []
    for token in libraries:
        if token in SYSTEM_LINK_FLAGS or token.startswith("-Wl,"):
            continue
        path = Path(token)
        if not path.is_absolute():
            if token.startswith("-") or not (build / path).resolve().is_relative_to(build):
                raise ValueError(f"Cannot attribute linker input of {target}: {token}")
            continue
        path = path.resolve()
        if not path.is_relative_to(build) and path not in result:
            result.append(path)
    return result


def component_records(library):
    """[(prefix, record)] of the components that one library file holds."""
    for prefix in Path(library).parents:
        folder = prefix / RECORDS
        if not folder.is_dir():
            continue
        result = []
        for path in sorted(folder.glob("*.json")):
            record = json.loads(path.read_text(encoding="utf-8"))
            if any((prefix / name).resolve() == Path(library).resolve() for name in record["libraries"]):
                result.append((prefix, record))
        return result
    return []


def components(build, target):
    """[(prefix, record)] for everything the program links from outside its build.

    A system shared library is left to check_dependencies. Anything else must
    be recorded: a static library would otherwise ship without its notice.
    """
    result, unknown = [], []
    for library in linked_inputs(build, target):
        records = component_records(library)
        if records:
            result += [entry for entry in records if entry not in result]
        elif not re.search(r"\.so(\.\d+)*$", library.name) or library.name.partition(".so")[0] + ".so" not in {
                name.partition(".so")[0] + ".so" for name in SYSTEM_LIBRARIES}:
            unknown.append(str(library))
    if unknown:
        raise ValueError("Libraries without a component record, build in the release image "
                         "(docs/LINUX_RELEASE.md): " + ", ".join(unknown))
    return result


def stage_libraries(build, stage, target):
    """Copy the recorded shared libraries of the program into <stage>/lib."""
    for prefix, record in components(build, target):
        for name in record["libraries"]:
            if ".so" not in PurePosixPath(name).name:
                continue
            destination = Path(stage) / "lib" / PurePosixPath(name).name
            destination.parent.mkdir(exist_ok=True)
            shutil.copyfile((prefix / name).resolve(), destination)
            destination.chmod(0o755)


def installed(path):
    """Package fields of one installed file, or None when no package owns it."""
    path = str(path)
    # A merged /usr keeps some files registered under their former directory.
    for name in dict.fromkeys([path, path.removeprefix("/usr"), "/usr" + path]):
        found = subprocess.run(["dpkg-query", "--search", name], capture_output=True, text=True)
        for line in found.stdout.splitlines():
            owner, _, file = line.partition(": ")
            if file == name and not owner.startswith("diversion "):
                fields = subprocess.check_output(
                    ["dpkg-query", "--show", "--showformat",
                     "${Package}\\t${Version}\\t${source:Package}\\t${source:Version}", owner.split(",")[0]],
                    text=True)
                return dict(zip(("package", "version", "source", "source_version"), fields.split("\t")))
    return None


def toolchain_notices(compiler, documents=Path("/usr/share/doc"), common=Path("/usr/share/common-licenses")):
    """{package: (fields, [notice files])} for toolchain code in every program."""
    result = {}
    for name in ALWAYS_LINKED:
        path = Path(subprocess.check_output([str(compiler), f"-print-file-name={name}"], text=True).strip())
        fields = installed(path.resolve()) if path.is_absolute() else None
        if fields is None:
            raise ValueError(f"Cannot attribute statically linked toolchain file: {name}")
        notice = documents / fields["package"] / "copyright"
        if not notice.is_file():
            raise ValueError(f"Installed package has no licence text: {fields['package']} ({notice})")
        # Debian notices name the full licence texts instead of repeating them.
        named = set(re.findall(re.escape(str(common)) + r"/([A-Za-z0-9.-]*[A-Za-z0-9])",
                               notice.read_text(encoding="utf-8", errors="replace")))
        result[fields["package"]] = (fields, [notice, *(common / text for text in sorted(named)
                                                        if (common / text).is_file())])
    return result


def notices(build, target, shipped, output, catalog_text, catalog):
    """Stage notices of everything in a Linux package except project sources.

    Returns ({shipped library: owner}, component descriptions). Nothing is
    written unless every library is attributed.
    """
    build, shipped = Path(build), Path(shipped)
    owners, described, texts = {}, [], []
    recorded = components(build, target)
    for prefix, record in recorded:
        for name in record["libraries"]:
            staged = shipped / "lib" / PurePosixPath(name).name
            if staged.is_file():
                if sha256(staged) != sha256(prefix / name):
                    raise ValueError(f"lib/{staged.name} is not the library of its component record")
                owners[f"lib/{staged.name}"] = record["name"]
        if not record["notices"]:
            raise ValueError(f"Component {record['name']} has no licence text")
        for name in record["notices"]:
            texts.append((prefix / name, f"{record['name']}/{PurePosixPath(name).name}"))
        described.append({key: record[key] for key in ("name", "version", "license", "source")})
    for path in shipped.glob("lib/*"):
        if f"lib/{path.name}" not in owners:
            raise ValueError(f"lib/{path.name}: no notice mapping for this library")
    compiler = re.search(r"^CMAKE_CXX_COMPILER:\w+=(.+)$", (build / "CMakeCache.txt").read_text(), re.MULTILINE)
    if not compiler:
        raise ValueError("The build names no C++ compiler")
    for package, (fields, files) in sorted(toolchain_notices(compiler[1]).items()):
        texts += [(files[0], f"toolchain/{package}/copyright"),
                  *((file, f"toolchain/common-licenses/{file.name}") for file in files[1:])]
        described.append({"name": package, "version": fields["version"], "license": "see notice",
                          "source": f"Ubuntu source package {fields['source']} {fields['source_version']}"})
    runtime = catalog["appimage_runtime"]
    for component in runtime["components"].values():
        texts += [(catalog_text(catalog, name), name) for name in component["texts"]]
    described += [{"name": f"{name} (AppImage runtime)", "version": component["version"],
                   "license": component["license"], "source": component["source"]}
                  for name, component in runtime["components"].items()]
    for source, name in texts:
        if not Path(source).is_file():
            raise ValueError(f"Missing licence text: {source}")
    for source, name in texts:
        destination = Path(output) / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(Path(source).resolve(), destination)
    return owners, described


def tool(folder, name, url, digest):
    """One pinned downloaded file."""
    path = Path(folder) / digest[:12] / name
    if not path.is_file():
        print(f"[package] fetching {url}", flush=True)
        path.parent.mkdir(parents=True, exist_ok=True)
        partial = path.with_name(name + ".part")
        urllib.request.urlretrieve(url, partial)
        partial.replace(path)
    if sha256(path) != digest:
        raise ValueError(f"Packaging tool digest differs: {path}")
    path.chmod(0o755)
    return path


def app_run(target, stage, config):
    """The start script: a writable per-player home around the read-only package.

    The runtime keeps settings, saves and mod choices beside argv[0]. Program
    files are links, renewed at each start because the mount point changes;
    player files and folders are never replaced.
    """
    if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*", target):
        raise ValueError(f"The target name cannot name a data folder variable: {target}")
    config_root = PurePosixPath(config).parts[0]
    skipped = {target, "mods", "lib", config_root}
    names = [path.name for path in sorted(Path(stage).iterdir()) if path.name not in skipped]
    # Only files are linked below the config folder: a player may keep ROMs or
    # other files there, so its folders must be real and writable.
    configs = ([config] if len(PurePosixPath(config).parts) == 1 else
               [path.relative_to(stage).as_posix() for path in sorted((Path(stage) / config_root).rglob("*"))
                if path.is_file()])
    links = [f"link {shlex.quote(name)}" for name in names if name not in DOCUMENTS]
    links += [f"document {shlex.quote(name)}" for name in names if name in DOCUMENTS]
    for name in configs:
        parent = PurePosixPath(name).parent.as_posix()
        if parent != ".":
            links.append(f'mkdir -p "$DATA"/{shlex.quote(parent)}')
        links.append(f"link {shlex.quote(name)}")
    return f'''#!/bin/sh
# Entry point of the {target} AppImage. The package is read-only, so settings,
# saves and mod choices live in {target.upper()}_HOME, by default
# ~/.local/share/{target}. LD_LIBRARY_PATH stays as it was: the program finds
# its libraries by a relative run path. The launcher gives the system programs
# that it starts (file dialogs, curl) the value recorded here.
set -eu
HERE="$(dirname "$(readlink -f "$0")")"
DATA="${{{target.upper()}_HOME:-${{XDG_DATA_HOME:-$HOME/.local/share}}/{target}}}"
mkdir -p "$DATA/mods/packages"
DATA="$(cd "$DATA" && pwd)"

# A file or folder of the player with the same name is kept.
link() {{
  if [ -L "$DATA/$1" ] || [ ! -e "$DATA/$1" ]; then
    ln -sfn "$HERE/usr/bin/$1" "$DATA/$1"
  fi
}}
# Earlier Linux releases copied these texts; the old copy must not outlive them.
document() {{
  [ -d "$DATA/$1" ] || ln -sfn "$HERE/usr/bin/$1" "$DATA/$1"
}}

ln -sfn "$HERE/usr/bin/{target}" "$DATA/{target}"
{chr(10).join(links)}
# The mod catalog is copied: the runtime writes choices beside the packages.
if [ -d "$HERE/usr/bin/mods/packages" ]; then
  cp -R "$HERE/usr/bin/mods/packages/." "$DATA/mods/packages/"
fi
export RECOMP_HOST_LD_LIBRARY_PATH="${{LD_LIBRARY_PATH-}}"
cd "$DATA"
exec "$DATA/{target}" "$@"
'''


def desktop_entry(target, name):
    if any(ord(character) < 32 for character in name):
        raise ValueError("The title name has control characters")
    escaped = name.replace("\\", "\\\\")
    return (f"[Desktop Entry]\nType=Application\nName={escaped} Recompiled\n"
            f"Exec={target}\nIcon={target}\nCategories=Game;\nTerminal=false\n")


def app_dir(stage, folder, target, name, config, icon_source, rasterize):
    """Lay out the AppDir: usr/bin is the player folder. It holds no links."""
    if folder.exists():
        shutil.rmtree(folder)
    shutil.copytree(stage, folder / "usr/bin")
    entry = desktop_entry(target, name)
    for path in (folder / f"{target}.desktop", folder / f"usr/share/applications/{target}.desktop"):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(entry, encoding="utf-8", newline="\n")
    suffix = icon_source.suffix.lower()
    icon = folder / (target + (".png" if suffix == ".xml" else suffix))
    if suffix == ".xml":
        rasterize(icon_source, icon)
    else:
        shutil.copyfile(icon_source, icon)
    size = "scalable" if suffix == ".svg" else "256x256"
    themed = folder / f"usr/share/icons/hicolor/{size}/apps/{icon.name}"
    themed.parent.mkdir(parents=True)
    shutil.copyfile(icon, themed)
    shutil.copyfile(icon, folder / ".DirIcon")
    (folder / "AppRun").write_text(app_run(target, stage, config), encoding="utf-8", newline="\n")
    for path in folder.rglob("*"):
        path.chmod(0o755 if path.is_dir() or path == folder / "AppRun" or is_elf(path) else 0o644)
    return folder


def verify(archive, folder, scratch):
    """Read the finished file back: same names, same bytes, runnable programs."""
    if scratch.exists():
        shutil.rmtree(scratch)
    scratch.mkdir(parents=True)
    subprocess.run([str(Path(archive).resolve()), "--appimage-extract"], cwd=scratch, check=True,
                   stdout=subprocess.DEVNULL)
    expected, packed = contents(folder), contents(scratch / "squashfs-root")
    if expected.keys() != packed.keys():
        raise ValueError("AppImage file list differs: " + ", ".join(sorted(expected.keys() ^ packed.keys())))
    for name, path in expected.items():
        if sha256(packed[name]) != sha256(path):
            raise ValueError(f"AppImage content differs: {name}")
        if os.access(path, os.X_OK) != os.access(packed[name], os.X_OK):
            raise ValueError(f"AppImage permissions differ: {name}")
    shutil.rmtree(scratch)


def appimage(stage, archive, work, target, name, config, icon_source, rasterize, runtime):
    """Write one checked player stage as an AppImage; returns its SHA-256."""
    archive = Path(archive).resolve()
    if archive.exists():
        raise ValueError(f"Package already exists: {archive}")
    highest = check_dependencies(contents(stage))
    print("[package] highest required system versions: "
          + ", ".join(f"{family} {version}" for family, version in highest.items()), flush=True)
    folder = app_dir(Path(stage), Path(work) / "AppDir", target, name, config, icon_source, rasterize)
    packer = tool(Path(work) / "downloads", *APPIMAGETOOL)
    loader = tool(Path(work) / "downloads", runtime["file"], runtime["url"], runtime["sha256"])
    environment = {**os.environ, "APPIMAGE_EXTRACT_AND_RUN": "1", "ARCH": "x86_64"}
    subprocess.run([str(packer), "--no-appstream", "--runtime-file", str(loader), str(folder), str(archive)],
                   env=environment, check=True)
    archive.chmod(0o755)
    verify(archive, folder, Path(work) / "verify")
    shutil.rmtree(folder)
    return sha256(archive)
