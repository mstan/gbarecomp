import argparse
import hashlib
import importlib.util
import json
import pathlib
import shutil
import tempfile
import unittest
from unittest.mock import patch

MODULE = pathlib.Path(__file__).resolve().parents[2] / "tools/collect_licenses.py"
spec = importlib.util.spec_from_file_location("collect_licenses", MODULE)
notices = importlib.util.module_from_spec(spec)
spec.loader.exec_module(notices)


class NoticeCatalog(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = pathlib.Path(self.temp.name)
        self.engine, self.ui = self.root / "engine", self.root / "ui"
        self.sources = notices.dependency_sources(self.engine, self.ui, netplay=True)
        for source in self.sources.values():
            source.parent.mkdir(parents=True, exist_ok=True)
            source.write_text("fixture notice")
        self.args = argparse.Namespace(engine=self.engine, ui=self.ui, output=self.root / "package/licenses",
            build_dir=None, dependencies=None, mingw=None, skip_system=True, system_doc=None,
            shipped_dir=None, tcc_source=None, cache_dir=self.root / "cache", title_root=None)

    def collect(self):
        with patch.object(notices, "source_url", return_value="https://example.invalid/source"), \
             patch.object(notices, "revision", return_value="a" * 40):
            notices.collect(self.args)

    def test_runtime_services_and_optional_netplay(self):
        with patch.object(notices.urllib.request, "urlopen", side_effect=AssertionError("unshipped compiler download")):
            self.collect()
        for core in notices.CORE_NAMES:
            self.assertTrue((self.args.output / f"recomp-{core}-core.txt").is_file())
        self.assertFalse((self.args.output / "recomp-net.txt").exists())
        self.assertFalse((self.args.output / "TinyCC").exists())
        build = self.root / "build"
        build.mkdir()
        (build / "CMakeCache.txt").write_text("GBARECOMP_NETPLAY:BOOL=ON\n")
        self.args.build_dir = build
        self.collect()
        self.assertTrue((self.args.output / "recomp-net.txt").is_file())
        self.assertTrue((self.args.output / "rbengine.txt").is_file())

    def test_pixel_filters_add_their_notices(self):
        for name in ("xbr", "scalefx"):
            notice = self.engine / "third_party" / name / "LICENSE"
            notice.parent.mkdir(parents=True)
            notice.write_text(f"{name} notice")
        self.args.build_dir = self.root / "build"
        self.args.build_dir.mkdir()
        cache = self.args.build_dir / "CMakeCache.txt"
        cache.write_text("GBARECOMP_ENABLE_PIXEL_FILTERS:BOOL=OFF\n")
        self.collect()
        self.assertFalse((self.args.output / "xBR.txt").exists())
        for option in ("GBARECOMP_ENABLE_PIXEL_FILTERS", "GBARECOMP_ENABLE_HQ2X"):
            shutil.rmtree(self.args.output)
            cache.write_text(f"{option}:BOOL=ON\n")
            self.collect()
            self.assertEqual((self.args.output / "xBR.txt").read_text(), "xbr notice")
            self.assertEqual((self.args.output / "ScaleFX.txt").read_text(), "scalefx notice")

    def test_missing_service_notice_fails_before_staging(self):
        self.sources["recomp-persistence-core"].unlink()
        with self.assertRaisesRegex(FileNotFoundError, "recomp-persistence-core"):
            self.collect()
        self.assertFalse(self.args.output.exists())

    def test_shipped_compiler_requires_matching_source(self):
        toolchain = self.args.output.parent / "overlay_toolchain/tcc"
        toolchain.mkdir(parents=True)
        (toolchain / "tcc.exe").write_bytes(b"fixture")
        self.args.tcc_source = self.root / "invalid.tar.bz2"
        self.args.tcc_source.write_bytes(b"wrong source")
        with self.assertRaisesRegex(RuntimeError, "checksum differs"):
            self.collect()

    def test_archive_recipe_rejects_an_unmatched_codec_release(self):
        self.args.archive_root = self.root / "archive"
        (self.args.archive_root / "include").mkdir(parents=True)
        (self.args.archive_root / "include/archive.h").write_text("#define ARCHIVE_VERSION_NUMBER 3008000\n")
        with self.assertRaisesRegex(RuntimeError, "3.8.11"):
            self.collect()

    def test_source_override_requires_exact_commit(self):
        self.args.title_root = self.root / "title"
        self.args.title_source = "https://github.com/fixture/title/tree/main"
        with self.assertRaisesRegex(RuntimeError, "exact public Git commit"):
            self.collect()


def pe_image(body=b"", linker=2):
    """Smallest PE header the notice scan reads, followed by the given body."""
    dos = bytearray(64)
    dos[0:2] = b"MZ"
    dos[0x3c:0x40] = (64).to_bytes(4, "little")
    return bytes(dos) + b"PE\0\0" + bytes(20) + b"\x0b\x02" + bytes((linker, 45)) + body


RUNTIME = notices.MINGW_RUNTIME_MARKER
MINGW_DLLS = ("SDL2.dll", "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll", "zlib1.dll")


def digest(data):
    return hashlib.sha256(data).hexdigest()


class WindowsNotices(unittest.TestCase):
    """Every shipped binary, static runtime, font and third-party image needs a notice."""

    collect = NoticeCatalog.collect

    def setUp(self):
        NoticeCatalog.setUp(self)
        self.shipped = self.args.output.parent
        self.mingw = self.root / "mingw"
        self.args.mingw, self.args.program = self.mingw, ["Fixture.exe"]
        for package in ("gcc-libs", "libwinpthread", "SDL2", "zlib", "angleproject", "libzstd", "zstd"):
            self.write(self.mingw / "share/licenses" / package / "LICENSE", f"{package} notice\n")
        self.write(self.mingw / "share/licenses/crt" / notices.MINGW_RUNTIME_NOTICE, "MinGW-w64 runtime licensing\n")
        self.write(self.mingw / "share/licenses/crt/COPYING.MinGW-w64.txt", "MinGW-w64 licensing\n")
        self.write(self.shipped / "Fixture.exe", pe_image(b"title " + RUNTIME))
        for name in MINGW_DLLS:
            self.ship_mingw(name, pe_image(name.encode() + RUNTIME))
        # Committed catalog stand-in: texts, a reviewed ANGLE build, a font, an image.
        self.catalog_root = self.root / "notices"
        self.texts = {"angleproject/Loader/LICENSE": "loader licence\n", "fonts/Face/OFL.txt": "OFL text\n",
                      "images/Flags/LICENSE": "flag licence\n"}
        for name, text in self.texts.items():
            self.write(self.catalog_root / name, text)
        self.angle = pe_image(b"ANGLE " + RUNTIME + b" LOADER_EVIDENCE")
        self.font, self.image = b"\x00\x01\x00\x00fixture font", b"\x89PNG fixture flags"
        self.catalog = {
            "texts": {name: {"url": "https://example.invalid/" + name, "sha256": digest(text.encode())}
                      for name, text in self.texts.items()},
            "angleproject": {
                "package": "fixture-angleproject 1.0", "recipe": "https://example.invalid/PKGBUILD",
                "components": {"Loader": {"license": "MIT", "source": "https://example.invalid/loader",
                                          "revision": "1" * 40, "texts": ["angleproject/Loader/LICENSE"]}},
                "reviewed_builds": [{"file": "libGLESv2.dll", "sha256": digest(self.angle),
                                     "evidence": {"Loader": [{"text": "LOADER_EVIDENCE"}]}}],
                "not_compiled_in": {"Overlay": "disabled"}},
            "fonts": {"Face.ttf": {"sha256": digest(self.font), "texts": ["fonts/Face/OFL.txt"]}},
            "images": {"flags.png": {"sha256": digest(self.image), "texts": ["images/Flags/LICENSE"]}},
        }
        self.save_catalog()
        catalog_patch = patch.object(notices, "NOTICE_ROOT", self.catalog_root)
        catalog_patch.start()
        self.addCleanup(catalog_patch.stop)

    def write(self, path, data):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data if isinstance(data, bytes) else data.encode())

    def ship_mingw(self, name, data):
        self.write(self.mingw / "bin" / name, data)
        self.write(self.shipped / name, data)

    def save_catalog(self):
        self.write(self.catalog_root / "catalog.json", json.dumps(self.catalog))

    def refused(self, pattern):
        with self.assertRaisesRegex(RuntimeError, pattern):
            self.collect()
        self.assertFalse(self.args.output.exists(), "nothing may be staged when a notice is missing")

    def receipt(self):
        return json.loads((self.args.output / "dependencies.json").read_text())

    def test_mingw_runtime_notice_follows_binary_evidence(self):
        self.collect()
        self.assertEqual((self.args.output / "crt" / notices.MINGW_RUNTIME_NOTICE).read_text(),
                         "MinGW-w64 runtime licensing\n")
        self.assertTrue((self.args.output / "crt/COPYING.MinGW-w64.txt").is_file())
        runtime = self.receipt()["static_runtimes"]["MinGW-w64-runtime"]
        self.assertEqual(sorted(runtime["binaries"]), sorted(["Fixture.exe", *MINGW_DLLS]))
        self.assertEqual(self.receipt()["binary_notices"]["SDL2.dll"], "SDL2")

    def test_missing_mingw_runtime_notice_fails_before_staging(self):
        (self.mingw / "share/licenses/crt" / notices.MINGW_RUNTIME_NOTICE).unlink()
        self.refused("MinGW-w64 runtime notice is missing")

    def test_mingw_runtime_needs_a_toolchain_notice_source(self):
        self.args.mingw = None
        self.refused("no MinGW toolchain")

    def test_gnu_linked_binary_without_known_runtime_is_refused(self):
        self.write(self.shipped / "Fixture.exe", pe_image(b"no runtime marker"))
        self.refused("Fixture.exe: GNU-linked binary without a recognised MinGW-w64 runtime")

    def test_unmapped_dll_is_refused(self):
        self.write(self.shipped / "libunknown.dll", pe_image(RUNTIME))
        self.refused("libunknown.dll: no notice mapping")

    def test_undeclared_program_is_refused(self):
        self.args.program = []
        self.refused("Fixture.exe: no notice mapping")

    def test_toolchain_dll_must_be_the_toolchain_file(self):
        self.write(self.shipped / "SDL2.dll", pe_image(b"rebuilt " + RUNTIME))
        self.refused("SDL2.dll: not an unmodified file of the MinGW toolchain")

    def test_archive_codecs_need_the_archive_recipe(self):
        self.ship_mingw("libzstd.dll", pe_image(b"zstd " + RUNTIME))
        self.refused("libzstd.dll: archive codec DLL without the archive notices recipe")

    def test_archive_runtime_maps_through_the_same_plan(self):
        archive_root = self.root / "archive"
        self.args.archive_root = archive_root
        self.ship_mingw("libzstd.dll", pe_image(b"zstd " + RUNTIME))
        self.write(archive_root / "bin/libarchive.dll", pe_image(b"libarchive " + RUNTIME))
        self.write(self.shipped / "libarchive.dll", pe_image(b"libarchive " + RUNTIME))
        plan = notices.notice_plan(self.args, self.shipped, self.args.output, notices.load_catalog(), False)
        self.assertEqual(plan["binaries"]["libzstd.dll"], "zstd")
        self.assertEqual(plan["binaries"]["libarchive.dll"], "libarchive")
        self.write(self.shipped / "libarchive.dll", pe_image(b"other build " + RUNTIME))
        with self.assertRaisesRegex(RuntimeError, "libarchive.dll: archive DLL is not the configured"):
            notices.notice_plan(self.args, self.shipped, self.args.output, notices.load_catalog(), False)

    def test_angle_third_party_notices_from_reviewed_build(self):
        self.ship_mingw("libGLESv2.dll", self.angle)
        self.collect()
        loader = self.args.output / "angleproject/third_party/Loader/LICENSE"
        self.assertEqual(loader.read_text(), "loader licence\n")
        listing = (self.args.output / "angleproject/THIRD_PARTY.md").read_text()
        self.assertIn("| Loader | libGLESv2.dll | MIT |", listing)
        self.assertIn("SHA-256 " + self.catalog["texts"]["angleproject/Loader/LICENSE"]["sha256"], listing)
        self.assertTrue((self.args.output / "angleproject/LICENSE").is_file())

    def test_unreviewed_angle_build_is_refused(self):
        self.ship_mingw("libGLESv2.dll", self.angle + b"newer build")
        self.refused("libGLESv2.dll: ANGLE build [0-9a-f]{64} has not been reviewed")

    def test_angle_component_needs_binary_evidence(self):
        self.catalog["angleproject"]["reviewed_builds"][0]["evidence"]["Loader"] = [{"hex": "deadbeef"}]
        self.save_catalog()
        self.ship_mingw("libGLESv2.dll", self.angle)
        self.refused("evidence for compiled-in Loader is missing")

    def test_changed_committed_text_is_refused(self):
        self.ship_mingw("libGLESv2.dll", self.angle)
        self.write(self.catalog_root / "angleproject/Loader/LICENSE", "edited\n")
        self.refused("angleproject/Loader/LICENSE is missing or changed")

    def test_fonts_ship_their_full_licence(self):
        self.write(self.shipped / "assets/fonts/Face.ttf", self.font)
        self.collect()
        self.assertEqual((self.args.output / "fonts/Face/OFL.txt").read_text(), "OFL text\n")
        self.assertIn("fonts/Face/OFL.txt", [entry["path"] for entry in self.receipt()["third_party_notices"]])

    def test_unknown_font_is_refused(self):
        self.write(self.shipped / "assets/fonts/Other.otf", b"OTTO other font")
        self.refused("assets/fonts/Other.otf: font has no reviewed notice mapping")

    def test_third_party_image_needs_its_reviewed_bytes(self):
        self.write(self.shipped / "assets/img/flags.png", self.image)
        self.collect()
        self.assertEqual((self.args.output / "images/Flags/LICENSE").read_text(), "flag licence\n")
        self.write(self.shipped / "assets/img/flags.png", self.image + b"redrawn")
        shutil.rmtree(self.args.output)
        self.refused("assets/img/flags.png: differs from the reviewed third-party image")


class CommittedCatalog(unittest.TestCase):
    """The committed upstream texts stay byte-exact and every mapping names one."""

    def test_texts_and_mappings_are_complete(self):
        catalog = notices.load_catalog()
        for name, record in catalog["texts"].items():
            path = notices.NOTICE_ROOT / name
            self.assertTrue(path.is_file(), name)
            self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), record["sha256"], name)
            self.assertTrue(record["url"].startswith("https://"), name)
        angle = catalog["angleproject"]
        for build in angle["reviewed_builds"]:
            self.assertRegex(build["sha256"], "^[0-9a-f]{64}$")
            for component, markers in build["evidence"].items():
                self.assertTrue(markers, component)
                self.assertTrue(angle["components"][component]["texts"], component)
        for component in angle["components"].values():
            for name in component["texts"]:
                self.assertIn(name, catalog["texts"])
        for entry in [*catalog["fonts"].values(), *catalog["images"].values()]:
            self.assertTrue(entry["texts"])
            for name in entry["texts"]:
                self.assertIn(name, catalog["texts"])
        for font in ("LatoLatin-Regular.ttf", "LatoLatin-Bold.ttf", "NotoSansSymbols2-Regular.ttf"):
            ofl = (notices.NOTICE_ROOT / catalog["fonts"][font]["texts"][0]).read_text(encoding="utf-8")
            self.assertIn("SIL OPEN FONT LICENSE Version 1.1", ofl)


if __name__ == "__main__":
    unittest.main()
