# Optional ROM archive input

Desktop titles can enable `GBARECOMP_ROM_ARCHIVES` at build time and set
`RunOptions::enable_rom_archives`. The optional dependency is libarchive 3.8.11
or newer. Builds without it keep raw ROM input and never advertise archives.

The launcher and runtime use the same decoder for ZIP, RAR (including RAR5) and
7z. Only a regular member with the title's exact expected SHA-1 is selected.
Unrelated files are ignored; byte-identical matching copies are one choice.
Raw ROMs still take priority when their identity matches, even if their filename
or leading bytes resemble an archive.

Archives must be unencrypted and single-part. Unsupported compression methods,
damaged archives and missing compatible images report an error. Input is bounded
to 128 MiB compressed, 32 MiB per member, 256 MiB total decoded data and 1024
entries. No member is extracted to the filesystem. Links cannot supply a ROM.

The original selected path is retained in the existing ROM cache and passed to
the existing native-save path policy. No writable-root selection, config name,
explicit save override or title save namespace is changed by decoding.

The UI byte-reader callback is optional. Its decoded bytes still pass the UI's
normal fingerprint checks; the callback does not grant a verification verdict.
Hosts providing it must use identical decoding when launching the selected path.

## Windows dependency build and packaging

Use a separate dependency workspace and install prefix, leaving the SDK intact.
The supported Windows source/notices recipe is libarchive 3.8.11:

- Source: <https://github.com/libarchive/libarchive/releases/download/v3.8.11/libarchive-3.8.11.tar.xz>
- SHA-256: `a3dc0872b1b39da34dc18ef1b944f0f11ffd37425d70ae04be679279f1cf43d2`

Use the same MinGW ABI as the title. Install the normal codec development
dependencies in that toolchain: zlib, bzip2, xz/liblzma, zstd, LZ4, libb2,
libiconv and libxml2. Keep upstream codec options at their defaults; disable
only the upstream tests and command-line utilities. For example, in PowerShell
from the dependency workspace with CMake, Ninja and MinGW on `PATH`:

```powershell
$archiveUrl = 'https://github.com/libarchive/libarchive/releases/download/v3.8.11/libarchive-3.8.11.tar.xz'
$archiveSha = 'a3dc0872b1b39da34dc18ef1b944f0f11ffd37425d70ae04be679279f1cf43d2'
Invoke-WebRequest $archiveUrl -OutFile libarchive-3.8.11.tar.xz
if ((Get-FileHash libarchive-3.8.11.tar.xz -Algorithm SHA256).Hash.ToLowerInvariant() -ne $archiveSha) {
    throw 'libarchive source checksum differs'
}
cmake -E tar xf libarchive-3.8.11.tar.xz
$archivePrefix = Join-Path $PWD 'libarchive-prefix'
$archiveFlags = "-O3 -DNDEBUG -g0 -ffile-prefix-map=$PWD=. -fmacro-prefix-map=$PWD=."
cmake -S libarchive-3.8.11 -B libarchive-build -G Ninja `
    -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON `
    "-DCMAKE_C_FLAGS_RELEASE=$archiveFlags" "-DCMAKE_INSTALL_PREFIX=$archivePrefix" `
    -DENABLE_TEST=OFF -DENABLE_TAR=OFF -DENABLE_CPIO=OFF -DENABLE_CAT=OFF -DENABLE_UNZIP=OFF
cmake --build libarchive-build --parallel 2
cmake --install libarchive-build --strip
$archiveNotices = Join-Path $archivePrefix 'share/licenses/libarchive'
New-Item -ItemType Directory -Path $archiveNotices -ErrorAction SilentlyContinue
Copy-Item libarchive-3.8.11/COPYING (Join-Path $archiveNotices 'COPYING')
Copy-Item libarchive-3.8.11/COPYING (Join-Path $archiveNotices 'LICENSE')
```

Configure the title through the shared consumer with these extra arguments:

```powershell
"--cmake-arg=-DLibArchive_INCLUDE_DIR:PATH=$archivePrefix/include"
"--cmake-arg=-DLibArchive_LIBRARY:FILEPATH=$archivePrefix/lib/libarchive.dll.a"
"--cmake-arg=-DCMAKE_PREFIX_PATH=$archivePrefix"
```

The shared packager reads those recorded paths, finds the archive DLL actually
imported by the executable in that prefix's `bin` or `lib` directory, and checks
its loaded version against `archive.h`. It stages that DLL before following
other imports into the selected MinGW SDK, so an older SDK archive DLL cannot
replace it. Missing or mismatched headers and DLLs fail packaging.

The existing license collector receives the same prefix with `--archive-root`.
It includes the original libarchive notice, checksum-verified corresponding
source and codec notices/source inputs, including LZ4 and the replaceable
libiconv DLL's source and build recipe. The normal shipped-DLL mapping also
includes libxml2. Builds with archive support off keep the existing packaging
path.
