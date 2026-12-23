# Furl

An archiver for Windows: a file format (`.furl`), an engine in C++26, a command line tool and an app.
ZIP, 7z, TAR, RAR and many other archives can be opened as well, and the first three made.

**[Download Furl](https://github.com/rockenrooster/Furl/releases/latest)**: `Furl-Setup.exe` installs it for you alone, without
administrator rights, and it can update itself afterwards. The ZIP file has the same programs for use without installing.

![An archive in Furl](docs/images/archive.png)

212 MB of mixed files ([Silesia](https://sun.aei.polsl.pl/~sdeor/index.php?page=silesia)), on eight cores of a Ryzen 9 5950X:

| | size | pack | unpack |
|---|---:|---:|---:|
| **Furl -1**, fast | 57.3 MB | 0.27 s | 0.11 s |
| **Furl -2**, balanced (default) | 44.7 MB | 0.82 s | 0.27 s |
| **Furl -3**, maximum | 44.0 MB | 2.2 s | 0.36 s |
| zstd (default) | 66.2 MB | 0.33 s | 0.23 s |
| zstd -T0 | 66.2 MB | 0.20 s | 0.23 s |
| zstd -19 -T0 | 52.8 MB | 21 s | 0.23 s |
| 7-Zip (default) | 49.6 MB | 23 s | 1.0 s |
| 7-Zip -mx9 | 48.7 MB | 59 s | 1.7 s |

Which level is for what:

- `-1` for when time counts: about as quick as zstd at its default level, with clearly smaller archives.
- `-2` for almost everything: usually smaller than 7-Zip at its strongest setting, in about a second. zstd's default is two to three
  times as quick to pack and a little quicker to unpack.
- `-3` for archives that are kept or sent: smaller still, by 1 to 3 % for text.

`docs/BENCHMARKS.md` has all numbers, the conditions, and the cases where Furl does not win.

## The app

| | | |
|---|---|---|
| ![Home](docs/images/home.png) | ![A new archive](docs/images/create.png) | ![Unfurling](docs/images/unfurling.png) |

`FurlApp.exe` opens, creates, updates, tests and extracts archives of all kinds. Drop files on it to furl them, or an archive
to unfurl it. Each archive is drawn as a roll whose stripes show what is inside. Light, dark and high contrast themes, keyboard
and screen reader support.

Settings has switches for the Explorer menu entries and the file type. Both are off until you turn them on.

**Updates.** At most once a day, when it starts, Furl asks GitHub for the number of the newest version. It sends nothing but its own, and Settings
can switch that off. If there is a newer one a small button appears. Nothing is downloaded before you press it, and nothing
is installed whose signature, size and checksum are not right.

## The command line

```
furl a photos.furl D:\Photos          create an archive, or add to it
furl x photos.furl -o D:\Restored     extract
furl l photos.furl                    list
furl t photos.furl                    test every checksum
furl d photos.furl "old/*"            delete from the archive
furl i photos.furl                    details
```

`-1`, `-2` (default) and `-3` choose between fast, balanced and maximum, `-p` sets a password, `furl` alone lists the rest.
The exit code is 0 if all went well, 1 if something failed or files had to be left out, 2 if the command makes no sense.

## Other formats

The name of a new archive decides on its format; the app has a list to choose from.

| | open, extract, test | create, add, delete | passwords |
|---|---|---|---|
| Furl | yes | yes | yes, the names are encrypted as well |
| ZIP | yes | yes | yes (AES-256; older ones can be opened) |
| 7z | yes | yes | yes, the names are encrypted as well |
| TAR, TAR.GZ, TAR.BZ2, TAR.XZ, TAR.ZST | yes | yes | |
| RAR, ISO, CAB, LZH, WIM, XAR, CPIO, RPM, AR and DEB, ARJ, DMG, VHD, MSI, CHM, UDF, SquashFS, WARC | yes | | open |
| single files packed with gzip, bzip2, xz, zstd, lz4, lzip, lzma, compress | yes | | |

All of them are packed with all cores, which makes TAR.GZ, TAR.BZ2 and large ZIP files several times faster than with the usual
tools. ZIP and GZIP are read by Furl itself. For the rest it uses the library behind the `tar` command that is a part of Windows, and
[7-Zip's](https://www.7-zip.org) `7z.dll`, which comes with Furl. Without that file next to the program most archives still
open, but not encrypted 7z and RAR, archives in several RAR parts, and the rarer kinds.

RAR archives can only be made by WinRAR; its licence does not allow anyone else to do that. TAR, ISO, CPIO and AR archives have no
checksums for the contents of files, so nobody can tell if those are damaged. Furl says so when it tests them.

## What it does differently

- **Many kinds of data, many methods.** Text goes through a dictionary of its words and a block sort. Programs have the
  operands of their instructions taken out into streams of their own. Tables are sorted backwards. Pictures and sound without
  compression are predicted from their neighbours. The rest gets a dictionary coder of its own. Samples decide, not file names.
- **Everything runs side by side.** Groups of 256 MB are read, searched for repeats and compressed by all cores at once, and
  written while the rest is still being compressed. Archives come out the same whatever the number of threads.
- **Whole files that repeat** anywhere within a group are stored once.
- **Safe with hostile archives.** Every number from an archive is checked, every block has a checksum, names that Windows would
  misinterpret are refused or changed, nothing is ever written outside of the chosen folder, and the reader is fuzzed with
  archives whose checksums are valid.
- **Encryption** with AES-256-GCM, including the names; the key comes from PBKDF2-SHA-512.

## Requirements

Windows 10 or 11 on an x86-64 processor with AVX2 and BMI2 (Intel since 2013, AMD since 2015).

Memory for large inputs, with 32 threads: 1.2 GB to compress at `-1`, 2.2 GB at `-2` and 3.5 GB at `-3`; 0.5 GB to extract what
`-1` has made, else up to 1.4 GB. With four threads (`-t 4`) it is 0.9, 1.6 and 2.2 GB, and 0.4 to 0.8 GB.

## Limits

- One archive is one file; Furl opens archives in several parts but does not make them, nor self-extracting ones.
- Links in archives of other kinds are not extracted; the list of files that were left out says so. Changing a TAR or ZIP archive
  keeps them, and everything else that Windows does not know, like owners and modes, as it was. 7z archives with links in them
  can only be read.
- Links to folders are stored as empty folders and not followed. Other names of the same file (hard links) become files of
  their own, which take next to no space in the archive.
- A damaged archive loses the blocks that are damaged and what depends on them. There is no recovery record.

## Building

Needs Visual Studio with the C++ tools (for headers and libraries), Clang 21 or later, CMake, Ninja and Python.

```
.\build.ps1                      release build into build\release\bin
.\build.ps1 -Preset msvc         the same with Microsoft's compiler
```

`CLAUDE.md` explains how the source is organised, `docs/FORMAT.md` the format, `docs/DESIGN.md` the app and `docs/RESEARCH.md` what
was tried. `release.ps1` makes a release.

## Licence

Furl is under the [MIT License](LICENSE).

It comes with `7z.dll` from 7-Zip by Igor Pavlov (https://www.7-zip.org, where its source code is, too). 7-Zip is licensed under the
GNU LGPL, some parts under BSD licenses, and its code for RAR may not be used to make a program that creates RAR archives. See
`third_party/7-Zip/License.txt`, which has to go along with the library.
