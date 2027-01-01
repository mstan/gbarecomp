import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import zipfile

spec = importlib.util.spec_from_file_location("consumer_package", Path(__file__).resolve().parents[2] / "tools/consumer_package.py")
package = importlib.util.module_from_spec(spec)
spec.loader.exec_module(package)


# Stands in for appimagetool: "packs" a folder as a script that extracts it.
PACKER = '''#!/bin/sh
shift # --appimage-extract-and-run
cp -Rp "$4" "$5.packed"
printf '#!/bin/sh\\ncp -Rp "%s" squashfs-root\\n' "$5.packed" > "$5"
'''


class PackageContract(unittest.TestCase):
    def test_title_payload_provenance_and_private_data_guard(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            title, build, mingw = root / "title", root / "build", root / "mingw"
            files = {title / "release.json": json.dumps({"target": "Fixture", "name": "Fixture Game",
                "repository": "fixture/game", "version": "1.0.0", "package": "fixture.view", "icon": "icon.svg",
                "default_variant": "europe", "variants": {"europe": {"config": "region.toml"}}}),
                title / "region.toml": "[rom]\nsha1='fixture'\n",
                title / "mods/preloaded/packages/fixture.view/1.0.0/manifest.toml": "fixture",
                title / "icon.svg": "<svg/>", title / "docs/check.txt": "fixture", title / "recomp/launcher/boxart.tga": "art",
                title / "recomp/launcher/boxart.png": "art", build / "assets/img/boxart.tga": "art",
                build / "CMakeCache.txt": "\n".join((
                    "GBARECOMP_BUILD_PROFILE:STRING=release",
                    "GBARECOMP_EXECUTION_PROFILE:STRING=hle",
                    "GBARECOMP_DEBUG_RINGS:BOOL=OFF", "CMAKE_BUILD_TYPE:STRING=Release",
                    "GBARECOMP_PICTURE_BACKEND:STRING=native-gpu",
                    "GBARECOMP_NATIVE_DRAW_JOBS:BOOL=ON",
                    "GBARECOMP_GPU_HD_EXPERIMENT:BOOL=ON")) + "\n",
                build / ("Fixture.exe" if os.name == "nt" else "Fixture"): "executable"}
            for name in ("README.md", "LICENSE", "PERMISSIONS.md", "baserom.md"):
                files[title / name] = name
            for name in ("SDL2.dll", "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll", "zlib1.dll", "libEGL.dll", "libGLESv2.dll"):
                files[mingw / "bin" / name] = "fixture DLL"
            for path, contents in files.items():
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(contents)
            (title / "gbarecomp/.git").mkdir(parents=True)
            packer = root / "packer"
            packer.write_text(PACKER, newline="\n")
            packer.chmod(0o755)
            tracked = {path.relative_to(title).as_posix() for path in files if path.is_relative_to(title)}
            args = ["package", "--project-root", str(title), "--build-dir", str(build),
                    "--mingw-root", str(mingw), "--out-dir", str(root / "out")]
            def git_output(command, **kwargs):
                if "ls-files" in command:
                    self.assertFalse(kwargs.get("text", False))
                    if "--stage" in command:
                        return b"" if Path(kwargs["cwd"]) != title else b"".join(
                            b"160000 " + b"a" * 40 + b" 0\t" + name + b"\0"
                            for name in (b"gbarecomp", b"recomp-ui"))
                    self.assertIn("--cached", command)
                    return b"\0".join(os.fsencode(name) for name in sorted(tracked)) + b"\0"
                if "ls-tree" in command:
                    return "160000 commit " + "a" * 40 + "\t" + command[-1] + "\n"
                if "status" in command:
                    return ""
                self.assertIn("rev-parse", command)
                return ("b" if Path(kwargs["cwd"]) == package.PACKAGER else "a") * 40 + "\n"
            with patch("sys.argv", args), patch.object(package, "run") as notices, \
                 patch.object(package.subprocess, "check_output", side_effect=git_output), \
                 patch.object(package, "stage_windows_dependencies"), \
                 patch.object(package.linux_package, "stage_libraries"), \
                 patch.object(package.linux_package.appimage_tools(), "fetch", return_value=packer), \
                 patch.object(package.shutil, "which", return_value="powershell"):
                package.main()
                license_calls = [call.args for call in notices.call_args_list
                                 if any(str(part).endswith("collect_licenses.py") for part in call.args)]
                self.assertEqual(len(license_calls), 1)
                self.assertIn("--title-root", license_calls[0])
                # The title executable is declared as the project's own program;
                # any other shipped binary needs a notice mapping of its own.
                program = list(map(str, license_calls[0]))
                self.assertEqual(program[program.index("--program") + 1],
                                 "Fixture.exe" if os.name == "nt" else "Fixture")
                self.assertTrue(any(str(part).endswith("check_release_artifact.py")
                                    for call in notices.call_args_list for part in call.args))
            stage = next(path for path in (root / "out").iterdir() if path.is_dir() and path.suffix != ".packed")
            self.assertEqual((stage / "region.toml").read_text(), files[title / "region.toml"])
            info = json.loads((stage / "build-info.json").read_text())
            self.assertEqual(info["pins"]["gbarecomp"], "a" * 40)
            self.assertEqual(info["packager"], "b" * 40)
            if os.name == "nt":
                with zipfile.ZipFile(next((root / "out").glob("*.zip"))) as archive:
                    self.assertIsNone(archive.testzip())
                    self.assertTrue(any(name.endswith("/region.toml") for name in archive.namelist()))
            else:
                image = next((root / "out").glob("*.AppImage"))
                self.assertEqual(image.with_name(image.name + ".sha256").read_text(),
                                 package.linux_package.sha256(image) + "  " + image.name + "\n")
                packed = image.with_name(image.name + ".packed")
                self.assertEqual((packed / "usr/bin/Fixture").read_text(), "executable")
                self.assertIn("FIXTURE_HOME", (packed / "AppRun").read_text())
            (title / "docs/private.gba").write_bytes(b"private fixture")
            # Tracked private bytes must still be refused by the real payload
            # guard, independently of the earlier untracked-input rejection.
            tracked.add("docs/private.gba")
            args[-1] = str(root / "rejected")
            with patch("sys.argv", args), patch.object(package, "run"), \
                 patch.object(package.subprocess, "check_output", side_effect=git_output), \
                 patch.object(package, "stage_windows_dependencies"), \
                 patch.object(package.linux_package, "stage_libraries"), \
                 patch.object(package.shutil, "which", return_value="powershell"), \
                 self.assertRaisesRegex(SystemExit, "Forbidden private data"):
                package.main()
            self.assertFalse(list((root / "rejected").glob("*.zip")))


if __name__ == "__main__":
    unittest.main()
