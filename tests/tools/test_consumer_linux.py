import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[2] / "tools"


def load(name):
    spec = importlib.util.spec_from_file_location(name, TOOLS / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


linux, container, driver, artifact = map(load, ("linux_package", "linux_container", "consumer_build",
                                               "check_release_artifact"))
ELF = linux.MAGIC + b"fixture"


class Folder(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def put(self, name, data=b"fixture"):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data if isinstance(data, bytes) else data.encode())
        return path


class Dependencies(Folder):
    def check(self, reports):
        for name in reports:
            self.put(f"stage/{name}", ELF)
        self.put("stage/README.md", "text")
        files = linux.contents(self.root / "stage")
        inspect = lambda path: reports[path.relative_to(self.root / "stage").as_posix()]
        return linux.check_dependencies(files, inspect)

    def test_packaged_and_system_libraries_pass(self):
        highest = self.check({
            "Game": (["libSDL2-2.0.so.0", "libc.so.6"], ["$ORIGIN/lib"], ["GLIBC_2.34", "GLIBC_2.4", "GLIBCXX_3.4.30"]),
            "lib/libSDL2-2.0.so.0": (["libm.so.6"], [], ["GLIBC_2.35"])})
        self.assertEqual(highest, {"GLIBC": "2.35", "GLIBCXX": "3.4.30"})

    def test_unpackaged_library_is_refused(self):
        for library in ("libpng16.so.16", "libOpenGL.so.0"):
            with self.subTest(library), self.assertRaisesRegex(ValueError, f"Game needs {library}"):
                self.check({"Game": ([library], ["$ORIGIN/lib"], [])})

    def test_library_must_be_where_the_run_path_looks(self):
        with self.assertRaisesRegex(ValueError, "Game needs libSDL2-2.0.so.0"):
            self.check({"Game": (["libSDL2-2.0.so.0"], [], []), "lib/libSDL2-2.0.so.0": ([], [], [])})

    def test_newer_system_than_the_floor_is_refused(self):
        with self.assertRaisesRegex(ValueError, "Game needs GLIBC_2.38, newer than the supported GLIBC_2.35"):
            self.check({"Game": (["libc.so.6"], ["$ORIGIN/lib"], ["GLIBC_2.38"])})

    def test_run_paths_stay_in_the_package(self):
        for path in ("/opt/lib", "", "$ORIGIN/../lib", "lib", "$ORIGIN/./x"):
            with self.subTest(path), self.assertRaisesRegex(ValueError, "run path outside the package"):
                self.check({"Game": ([], [path], [])})

    def test_build_and_check_agree_on_the_run_path(self):
        args = argparse.Namespace(variant="usa", generated_dir=None, build_dir=self.root / "build",
            engine=self.root, ui=self.root, producer=None, mingw_root=None, cmake="cmake", jobs=2, skip_regen=False,
            rom=self.root / "r", bios=self.root / "b", cmake_arg=[], generation_inputs={}, profile="release",
            version=None, package=True, staged_pins=False)
        meta = {"target": "Game", "variants": {"usa": {"config": "game.toml"}}}
        flag = f"-DCMAKE_INSTALL_RPATH={linux.RUNPATH}"
        for platform, profile, expected in (("linux", "release", True), ("linux", "quick", False),
                                            ("win32", "release", False)):
            args.profile = profile
            with patch.object(driver.sys, "platform", platform):
                self.assertEqual(flag in driver.commands(self.root, meta, args)[0], expected, (platform, profile))

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("objdump"), "needs a Linux objdump")
    def test_objdump_report_is_understood(self):
        needed, _, versions = linux.dynamic(Path(sys.executable).resolve())
        self.assertIn("libc.so.6", needed)
        self.assertTrue(any(version.startswith("GLIBC_2.") for version in versions))


class LinkRecord(Folder):
    def record(self, libraries, target="Game"):
        self.put("build/build.ninja", "rule x\nbuild other: CXX_EXECUTABLE_LINKER__other_Release a.o\n"
                 "  LINK_LIBRARIES = /nowhere/libother.a\n"
                 f"build {target}: CXX_EXECUTABLE_LINKER__{target}_Release a.o | b.a || c\n"
                 f"  FLAGS = x\n  LINK_LIBRARIES = {libraries}\n")
        return self.root / "build"

    def component(self, name="freetype", library="lib/libfreetype.a", notices=("share/LICENSE",)):
        self.put(f"prefix/{library}", ELF)
        for notice in notices:
            self.put(f"prefix/{notice}", f"{name} licence")
        self.put(f"prefix/{linux.RECORDS}/{name}.json", json.dumps({"name": name, "version": "1", "license": "MIT",
            "source": "https://example.invalid/", "libraries": [library], "notices": list(notices)}))
        return (self.root / "prefix" / library).as_posix()

    def test_components_come_from_the_link_line(self):
        freetype = self.component()
        self.component("libpng", notices=("share/PNG",))
        sdl = self.component("SDL2", "lib/libSDL2-2.0.so.0")
        self.component("unused", "lib/libunused.a")
        build = self.record(f"-Wl,-rpath,$ORIGIN/lib engine/libcore.a {freetype} {sdl} "
                            f"{self.root.as_posix()}/system/libGL.so -lm -ldl")
        names = [record["name"] for _, record in linux.components(build, "Game")]
        self.assertEqual(names, ["freetype", "libpng", "SDL2"])
        linux.stage_libraries(build, self.put("stage/Game").parent, "Game")
        self.assertEqual(sorted(linux.contents(self.root / "stage")), ["Game", "lib/libSDL2-2.0.so.0"])

    def test_unrecorded_libraries_are_refused(self):
        for library in ("libz.a", "libpng16.so", "libOpenGL.so", "libm.a"):
            with self.subTest(library), self.assertRaisesRegex(ValueError, "without a component record"):
                linux.components(self.record(f"{self.root.as_posix()}/system/{library}"), "Game")

    def test_unattributable_link_inputs_are_refused(self):
        for token in ("-lfreetype", "../elsewhere/libx.a"):
            with self.subTest(token), self.assertRaisesRegex(ValueError, "Cannot attribute"):
                linux.linked_inputs(self.record(token), "Game")

    def test_missing_link_record_is_refused(self):
        with self.assertRaisesRegex(ValueError, "no link step for Absent"):
            linux.linked_inputs(self.record("-lm"), "Absent")
        with self.assertRaisesRegex(ValueError, "needs the Ninja build record"):
            linux.linked_inputs(self.root, "Game")

    def notices(self, build, catalog):
        self.put("build/CMakeCache.txt", "CMAKE_CXX_COMPILER:FILEPATH=/usr/bin/g++\n")
        self.put("stage/Game", ELF)
        copyright = self.put("doc/libc/copyright", "libc licence")
        with patch.object(linux, "toolchain_notices", return_value={
                "libc6-dev": ({"version": "2", "source": "glibc", "source_version": "2"}, [copyright])}):
            return linux.notices(build, "Game", self.root / "stage", self.root / "licenses",
                                 lambda _, name: self.root / "texts" / name, catalog)

    def test_notices_cover_every_component(self):
        self.put("texts/runtime/fuse", "fuse licence")
        catalog = {"appimage_runtime": {"components": {"libfuse": {
            "version": "3", "license": "LGPL-2.1-only", "source": "https://example.invalid/", "texts": ["runtime/fuse"]}}}}
        sdl = self.component("SDL2", "lib/libSDL2-2.0.so.0")
        build = self.record(f"{self.component(notices=('share/FTL',))} {sdl}")
        self.put("stage/Game", ELF)
        linux.stage_libraries(build, self.root / "stage", "Game")
        owners, described = self.notices(build, catalog)
        self.assertEqual(owners, {"lib/libSDL2-2.0.so.0": "SDL2"})
        self.assertEqual([entry["name"] for entry in described],
                         ["freetype", "SDL2", "libc6-dev", "libfuse (AppImage runtime)"])
        self.assertEqual(sorted(linux.contents(self.root / "licenses")),
                         ["SDL2/LICENSE", "freetype/FTL", "runtime/fuse", "toolchain/libc6-dev/copyright"])
        self.put("stage/lib/libextra.so", ELF)
        with self.assertRaisesRegex(ValueError, "libextra.so: no notice mapping"):
            self.notices(build, catalog)
        (self.root / "stage/lib/libextra.so").unlink()
        self.put("stage/lib/libSDL2-2.0.so.0", ELF + b"changed")
        with self.assertRaisesRegex(ValueError, "not the library of its component record"):
            self.notices(build, catalog)

    def test_component_without_its_licence_is_refused(self):
        catalog = {"appimage_runtime": {"components": {}}}
        build = self.record(self.component(notices=()))
        with self.assertRaisesRegex(ValueError, "has no licence text"):
            self.notices(build, catalog)
        build = self.record(self.component())
        (self.root / "prefix/share/LICENSE").unlink()
        with self.assertRaisesRegex(ValueError, "Missing licence text"):
            self.notices(build, catalog)
        self.assertFalse((self.root / "licenses").exists())


class PlayerHome(Folder):
    """The start script, run as a player would run it."""
    CONFIG = "variants/usa/game.toml"

    def setUp(self):
        super().setUp()
        for name in ("README.md", "assets/ui.css", "keybinds default.ini", "lib/libSDL2-2.0.so.0",
                     "mods/packages/filter/1.0.0/manifest.toml", self.CONFIG):
            self.put(f"app/usr/bin/{name}", f"packaged {name}")
        program = self.put("app/usr/bin/Game", '#!/bin/sh\necho "$0|$PWD|${LD_LIBRARY_PATH-unset}|$RECOMP_HOST_LD_LIBRARY_PATH|$*"\n')
        program.chmod(0o755)
        script = linux.app_run("Game", self.root / "app/usr/bin", self.CONFIG)
        self.apprun = self.put("app/AppRun", script)
        self.home = self.root / "home"

    def test_script_names_only_program_files(self):
        text = self.apprun.read_text()
        self.assertIn("link assets\n", text)
        self.assertIn("link 'keybinds default.ini'\n", text)
        self.assertIn("document README.md\n", text)
        self.assertIn(f"link {self.CONFIG}\n", text)
        self.assertNotIn("link lib\n", text)
        self.assertNotIn("link mods", text)
        self.assertNotIn("export LD_LIBRARY_PATH", text)
        with self.assertRaisesRegex(ValueError, "cannot name a data folder"):
            linux.app_run("Bad-Name", self.root / "app/usr/bin", self.CONFIG)

    def start(self, *arguments, **environment):
        env = {"PATH": os.environ["PATH"], "HOME": str(self.home), **environment}
        return subprocess.run(["sh", str(self.apprun), *arguments], env=env, check=True,
                              capture_output=True, text=True).stdout.strip()

    @unittest.skipIf(os.name == "nt", "AppRun is a Linux start script")
    def test_clean_home(self):
        self.home.mkdir()
        data = self.home / ".local/share/Game"
        self.assertEqual(self.start("--rom", "a b"), f"{data}/Game|{data}|unset||--rom a b")
        self.assertTrue(self.start(LD_LIBRARY_PATH="/system").endswith("|/system|/system|"))
        self.assertEqual((data / self.CONFIG).read_text(), f"packaged {self.CONFIG}")
        self.assertFalse((data / "variants/usa").is_symlink())
        self.assertFalse((data / "mods/packages/filter").is_symlink())
        self.assertFalse((data / "lib").exists())

    @unittest.skipIf(os.name == "nt", "AppRun is a Linux start script")
    def test_home_override_and_xdg(self):
        self.assertIn(f"|{self.root}/x/Game|", self.start(XDG_DATA_HOME=str(self.root / "x")))
        self.assertIn(f"|{self.root}/own|", self.start(XDG_DATA_HOME=str(self.root / "x"),
                                                       GAME_HOME=str(self.root / "own")))

    @unittest.skipIf(os.name == "nt", "AppRun is a Linux start script")
    def test_update_keeps_player_data_and_renews_program_files(self):
        data = "home/.local/share/Game"
        kept = {name: self.put(f"{data}/{name}", f"player {name}") for name in
                ("config.ini", "saves/game.sav", "mods/state.toml", "mods/packages/own/1.0.0/manifest.toml",
                 "variants/usa/roms/own.gba", self.CONFIG)}
        old = self.put(f"{data}/README.md", "old release text")
        stale = self.root / data / "assets"
        stale.symlink_to("/tmp/.mount_gone/usr/bin/assets")
        for _ in range(2):
            self.start()
            for name, path in kept.items():
                self.assertEqual(path.read_text(), f"player {name}")
            self.assertEqual(old.read_text(), "packaged README.md")
            self.assertEqual((stale / "ui.css").read_text(), "packaged assets/ui.css")
        self.assertTrue((self.root / data / "mods/packages/filter/1.0.0/manifest.toml").is_file())


class Image(Folder):
    def test_desktop_entry(self):
        self.assertIn("Name=Fixture Game Recompiled\nExec=Game\nIcon=Game\n", linux.desktop_entry("Game", "Fixture Game"))
        with self.assertRaisesRegex(ValueError, "control characters"):
            linux.desktop_entry("Game", "Fixture\nExec=other")

    def test_folder_holds_the_player_stage(self):
        self.put("stage/Game", ELF)
        self.put("stage/game.toml", "config")
        icon = self.put("icon.svg", "<svg/>")
        folder = linux.app_dir(self.root / "stage", self.root / "AppDir", "Game", "Fixture", "game.toml", icon, None)
        self.assertEqual(sorted(linux.contents(folder)), [
            ".DirIcon", "AppRun", "Game.desktop", "Game.svg", "usr/bin/Game", "usr/bin/game.toml",
            "usr/share/applications/Game.desktop", "usr/share/icons/hicolor/scalable/apps/Game.svg"])
        self.assertIn("\nlink game.toml\n", (folder / "AppRun").read_text())

    @unittest.skipIf(os.name == "nt", "runs a Linux program")
    def test_finished_file_is_read_back(self):
        self.put("folder/usr/bin/Game", ELF).chmod(0o755)
        shutil.copytree(self.root / "folder", self.root / "packed")
        archive = self.put("Game.AppImage", f'#!/bin/sh\ncp -Rp "{self.root}/packed" squashfs-root\n')
        archive.chmod(0o755)
        check = lambda: linux.verify(archive, self.root / "folder", self.root / "scratch")
        check()
        packed = self.root / "packed/usr/bin/Game"
        packed.chmod(0o644)
        with self.assertRaisesRegex(ValueError, "permissions differ"):
            check()
        packed.chmod(0o755)
        packed.write_bytes(ELF + b"x")
        with self.assertRaisesRegex(ValueError, "content differs"):
            check()
        packed.unlink()
        with self.assertRaisesRegex(ValueError, "file list differs"):
            check()

    def test_tools_are_pinned(self):
        data = self.put("served", "tool")
        digest = hashlib.sha256(b"tool").hexdigest()
        tools = linux.appimage_tools()
        self.assertEqual(tools.fetch(self.root / "cache", ("tool", data.as_uri(), digest)).read_bytes(), b"tool")
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            tools.fetch(self.root / "cache", ("tool", data.as_uri(), "0" * 64))
        runtime = json.loads((TOOLS / "notices/catalog.json").read_text(encoding="utf-8"))["appimage_runtime"]
        for url in (tools.APPIMAGETOOL[1], runtime["url"]):
            self.assertNotIn("continuous", url)

    def test_existing_image_is_not_replaced(self):
        archive = self.put("Game.AppImage", "published")
        with self.assertRaisesRegex(ValueError, "already exists"):
            linux.appimage(self.root, archive, self.root, "Game", "Fixture", "game.toml", None, None, None)

    def test_home_folder_in_a_linux_program_is_a_build_path(self):
        find = lambda text: artifact.ELF_PATH.search(text)
        for text in (b"\0/home/someone/src/a.cpp\0", b"/root/work/file.c\0", b"/mnt/f/Projects/x\0"):
            self.assertTrue(find(text), text)
        for text in (b"/work/title/a.c\0", b"/usr/share/fonts\0", b"$HOME/.local\0", b"/home/%s/x\0"):
            self.assertFalse(find(text), text)


class Container(Folder):
    def arguments(self, **changes):
        self.put("title/release.json", "{}")
        self.put("title/gbarecomp/CMakeLists.txt")
        (self.root / "title/.git").mkdir(exist_ok=True)
        (self.root / "work").mkdir(exist_ok=True)
        values = dict(title=self.root / "title", work=self.root / "work", rom=self.put("rom"), bios=self.put("bios"),
                      ccache=None, image=container.IMAGE, name=None, shell=False)
        return argparse.Namespace(**{**values, **changes})

    def command(self, words=(), engine="title/gbarecomp", **changes):
        args = self.arguments(**changes)
        with patch.object(container, "ENGINE", self.root / engine):
            return container.run_command(args, list(words))

    def test_release_runs_the_shared_consumer_build(self):
        command = self.command(["--jobs", "4"])
        at = command.index(container.IMAGE)
        self.assertEqual(command[at + 3:at + 5], ["/work/title/gbarecomp/platform/android/third_party/SDL", "/work/out/deps"])
        build = command[at + 5:]
        self.assertEqual(build[:2], ["python3.11", "/work/title/gbarecomp/tools/consumer_build.py"])
        self.assertIn("--package", build)
        self.assertEqual(build[-2:], ["--jobs", "4"])
        inputs = [part for part in command if "/release-input/" in part and part.startswith("type=bind")]
        self.assertEqual(len(inputs), 2)
        self.assertTrue(all(part.endswith(",readonly") for part in inputs))

    def test_separate_packaging_checkout_is_read_only(self):
        (self.root / "engine/.git").mkdir(parents=True)
        command = self.command(engine="engine")
        self.assertTrue(any(part.endswith("target=/work/packager,readonly") for part in command))
        self.assertIn("/work/packager/tools/consumer_build.py", command)
        (self.root / "engine/.git").rmdir()
        with self.assertRaisesRegex(ValueError, "normal engine clone"):
            self.command(engine="engine")

    def test_incomplete_inputs_are_refused(self):
        with self.assertRaisesRegex(ValueError, "needs the original --rom and --bios"):
            self.command(bios=None)
        args = self.arguments()
        (self.root / "title/.git").rmdir()
        with self.assertRaisesRegex(ValueError, "normal clone"):
            container.run_command(args, [])


if __name__ == "__main__":
    unittest.main()
