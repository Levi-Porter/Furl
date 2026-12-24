# Furl

An archiver for Windows: a file format (`.furl`), an engine in Rust, a command line tool and an app.
ZIP, 7z, TAR, RAR and many other archives can be opened as well, and the first three made.

**[Download Furl](https://github.com/rockenrooster/Furl/releases/latest)**: `Furl-Setup.exe` installs it for everybody who uses the
PC, which takes administrator rights, and it can update itself afterwards. The ZIP file has the same programs for use without installing.

![An archive in Furl](docs/images/archive.png)

**A folder**: Python's source code, 101 MB in 4,498 files, on eight cores of a Ryzen 9 5950X that had some other work to do as well.
zstd needs tar for that.

| | size | pack | unpack |
|---|---:|---:|---:|
| **Furl -1**, fast | 23.9 MB | 0.31 s | 2.4 s |
| **Furl -2**, balanced (default) | 19.8 MB | 0.76 s | 2.0 s |
| **Furl -3**, maximum | 19.7 MB | 1.3 s | 2.2 s |
| tar + zstd (default) | 26.5 MB | 1.4 s | 2.9 s |
| 7-Zip (default) | 20.6 MB | 30 s | 4.6 s |
| 7-Zip -mx9 | 20.0 MB | 40 s | 5.4 s |

**One large file** with mixed contents, 212 MB ([Silesia](https://sun.aei.polsl.pl/~sdeor/index.php?page=silesia)), on all 16 cores:

| | size | pack | unpack |
|---|---:|---:|---:|
| **Furl -1**, fast | 57.6 MB | 0.16 s | 0.10 s |
| **Furl -2**, balanced (default) | 48.5 MB | 0.28 s | 0.18 s |
| **Furl -3**, maximum | 44.0 MB | 1.8 s | 0.31 s |
| zstd (default) | 66.2 MB | 0.45 s | 0.35 s |
| zstd -T0 | 66.2 MB | 0.27 s | 0.32 s |
| 7-Zip (default) | 49.6 MB | 27 s | 1.0 s |
| 7-Zip -mx9 | 48.7 MB | 99 s | 2.7 s |

**A large folder whose files have much in common**: 7.3 GB in 13,847 files that the Rust compiler had left in a project, on all 16 cores. The same goes
for backups and for several versions of something: what repeats is found however far apart it is.

| | size | pack | unpack | memory to pack |
|---|---:|---:|---:|---:|
| **Furl -1**, fast | 1,386 MB | 3.9 s | 6.0 s | 1.9 GB |
| **Furl -2**, balanced (default) | 1,224 MB | 5.2 s | 6.7 s | 2.3 GB |
| **Furl -3**, maximum | 796 MB | 23 s | 8.5 s | 4.0 GB |
| tar + zstd -T0 | 2,084 MB | 18 s | 20 s | 0.2 GB |
| 7-Zip (default) | 1,260 MB | 145 s | 22 s | 8.2 GB |
| 7-Zip -mx9 | 897 MB | 252 s | 17 s | 43.7 GB |

Which level is for what:

- `-1` for when time counts: quicker still, with archives that are clearly smaller than those of zstd at its default level.
- `-2` for almost everything. Folders usually come out smaller than with 7-Zip at its strongest setting (a few kinds of files up to 0.5 %
  larger), and sooner than with tar and zstd, in both directions. Large folders of programs and libraries like the one above are the exception:
  there `-3` is worth its time. The same goes for most large files on many cores; with eight, zstd can be
  up to 1.4 times as quick there.
- `-3` for archives that are kept or sent: programs and large files get another 9 to 15 % smaller, in two to five times the time.

`docs/BENCHMARKS.md` has all numbers, the conditions, and the cases where Furl does not win.

## The app

| | | |
|---|---|---|
| ![Home](docs/images/home.png) | ![A new archive](docs/images/create.png) | ![Unfurling](docs/images/unfurling.png) |

`FurlApp.exe` opens, creates, updates, tests and extracts archives of all kinds. Drop files on it to furl them, or an archive
to unfurl it. Each archive is drawn as a roll whose stripes show what is inside. Light, dark and high contrast themes, keyboard
and screen reader support.

**Right-click menu.** One entry, "Furl", opens to all commands. "Furl here" packs files and folders at once, and "Furl into an archive..." asks for
name and kind first. Archives of all kinds also have "Unfurl here" and "Unfurl to...". A job from there has a small window, which closes by itself a second after all
went well. Windows 11 shows the entry under "Show more options".

**Self-extracting archives.** Choose `.furl.exe` for a new one: it unpacks itself on any PC with Windows 10 or 11, for people who do not have Furl. They
choose where it goes in a small window, and you can suggest a file that is opened afterwards, a `setup.exe` for example. Windows usually hides `.exe`, so
they see "photos.furl" with Furl's icon. Furl opens and changes them like any other archive, and opens those of 7-Zip and WinRAR.

**Installing.** Furl goes into Program Files. The installer has a tick for the right-click menu, for opening `.furl` files with Furl, for offering
Furl under "Open with" for ZIP, 7z, RAR and other archives, and for the `furl` command in the command line (PATH). Untick what you do not want;
the first three are switches in Settings as well. Versions 1.0 and 1.1 were installed for one user, in AppData: such a copy moves over by
itself, and your settings stay in your profile.

**Updates.** At most once a day, when it starts, Furl asks GitHub for the number of the newest version. It sends nothing but its own, and Settings
can switch that off. If there is a newer one a small button appears. Nothing is downloaded before you press it, and nothing
is installed whose signature, size and checksum are not right. Then Windows asks for permission.

## The command line

```
furl a photos.furl D:\Photos          create an archive, or add to it
furl a photos.furl.exe D:\Photos      the same as a program that unpacks itself
furl x photos.furl -o D:\Restored     extract
furl l photos.furl                    list
furl t photos.furl                    test every checksum
furl d photos.furl "old/*"            delete from the archive
furl i photos.furl                    details
```

`-1`, `-2` (default) and `-3` choose between fast, balanced and maximum, `-p` sets a password, `furl` alone lists the rest.
A self-extracting archive can be told what to do as well: `photos.furl.exe -s -o D:\Restored` works without a window, `-y` without questions, `-?` lists all.
The exit code is 0 if all went well, 1 if something failed or files had to be left out, 2 if the command makes no sense, and 130 after Ctrl+C.

## Other formats

The name of a new archive decides on its format; the app has a list to choose from.

| | open, extract, test | create, add, delete | passwords |
|---|---|---|---|
| Furl, also self-extracting (`.furl.exe`) | yes | yes | yes, the names are encrypted as well |
| self-extracting archives of 7-Zip and WinRAR | yes | | open |
| ZIP | yes | yes | yes (AES-256; older ones can be opened) |
| 7z | yes | yes | yes, the names are encrypted as well |
| TAR, TAR.GZ, TAR.BZ2, TAR.XZ, TAR.ZST | yes | yes | |
| RAR, ISO, CAB, LZH, WIM, XAR, CPIO, RPM, AR and DEB, ARJ, DMG, VHD, MSI, CHM, UDF, SquashFS, WARC | yes | | open |
| single files packed with gzip, bzip2, xz, zstd, lz4, lzip, lzma, compress | yes | | |

All of them are packed with all cores, which makes TAR.GZ, TAR.BZ2 and large ZIP files several times faster than with the usual
tools. ZIP and GZIP are read by Furl itself. For the rest it uses the library behind the `tar` command that is a part of Windows, and
[7-Zip's](https://www.7-zip.org) `7z.dll`, which comes with Furl. Without that file next to the program most archives still
open, but not encrypted 7z and RAR, archives in several RAR parts, and the rarer kinds. Self-extracting archives need `Furl.sfx`, which has to lie
there as well.

RAR archives can only be made by WinRAR; its licence does not allow anyone else to do that. TAR, ISO, CPIO and AR archives have no
checksums for the contents of files, so nobody can tell if those are damaged. Furl says so when it tests them.

## What it does differently

- **Many kinds of data, many methods.** Text goes through a dictionary of its words and a block sort. Programs have the
  operands of their instructions taken out into streams of their own. Tables are sorted backwards. Pictures and sound without
  compression are predicted from their neighbours. The rest gets a dictionary coder of its own. Samples decide, not file names.
- **Everything runs side by side.** Groups of 256 MB are read, searched for repeats and compressed by all cores at once, and
  written while the rest is still being compressed. Archives come out the same whatever the number of threads.
- **What repeats is stored once**, however far apart it is in the archive: whole files, other versions of them, or parts of a few hundred bytes.
- **Safe with hostile archives.** Every number from an archive is checked, every block has a checksum, names that Windows would
  misinterpret are refused or changed, nothing is ever written outside of the chosen folder, and the reader is fuzzed with
  archives whose checksums are valid.
- **Encryption** with AES-256-GCM, including the names; the key comes from PBKDF2-SHA-512.

## Requirements

Windows 10 or 11 on an x86-64 processor with AVX2 and BMI2 (Intel since 2013, AMD since 2015).

Memory for several gigabytes, with 32 threads: up to 1.9 GB to compress at `-1`, 2.4 GB at `-2` and 4 GB at `-3`, and up to 1.9 GB to extract. With
four threads (`-t 4`) it is 1.3, 1.4 and 2.8 GB, and 1.5 GB. Smaller inputs need less. If files far apart have much in common, extracting takes up to a
quarter of the free memory in addition, 4 GB at most; with less it only takes longer.

## Limits

- One archive is one file; Furl opens archives in several parts but does not make them.
- What makes an archive self-extracting takes 1.6 MB. It needs the same processor as Furl does. Windows warns about programs from the internet that nobody
  has signed; whoever has a certificate can sign them like any other program.
- Links in archives of other kinds are not extracted; the list of files that were left out says so. Changing a TAR or ZIP archive
  keeps them, and everything else that Windows does not know, like owners and modes, as it was. 7z archives with links in them
  can only be read.
- Links to folders are stored as empty folders and not followed. Other names of the same file (hard links) become files of
  their own, which take next to no space in the archive.
- A damaged archive loses the blocks that are damaged and what depends on them. There is no recovery record.

## Building

Needs [Rust](https://rustup.rs) (rustup takes the version from `rust-toolchain.toml`), the C++ build tools of Visual Studio with a Windows SDK (for
the linker, the C runtime and the resource compiler) and PowerShell 7. The installer also needs [Inno Setup 6](https://jrsoftware.org/isinfo.php).

```
.\build.ps1 -ProgramsOnly       target\release\FurlApp.exe, furl.exe and Furl.sfx
.\build.ps1                     also what people get, in dist\: a folder, the same as a ZIP file, and the installer
cargo test --profile quick      the tests, a few minutes
```

`CLAUDE.md` explains how the source is organised, `docs/FORMAT.md` the format, `docs/DESIGN.md` the app and `docs/RESEARCH.md` what
was tried. `release.ps1` makes a release. Up to version 1.1.1 Furl was written in C++; that is in the history.

## Licence

Furl is under the [MIT License](LICENSE). `THIRD-PARTY-NOTICES.md` lists what others have contributed to the programs, with their licences.

It comes with `7z.dll` from 7-Zip by Igor Pavlov (https://www.7-zip.org, where its source code is, too). 7-Zip is licensed under the
GNU LGPL, some parts under BSD licenses, and its code for RAR may not be used to make a program that creates RAR archives. See
`third_party/7-Zip/License.txt`, which has to go along with the library.
