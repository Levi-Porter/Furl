# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

Furl is an archive format (`.furl`), a C++26 engine for it, a command line tool (`furl.exe`) and a Windows app
(`FurlApp.exe`). Aims: smaller than 7-Zip -mx9, quicker than zstd in both directions, on many-core x86-64 machines (AVX2 and
BMI2 are required). It opens and makes archives of other kinds as well. `docs/FORMAT.md` describes the format, `docs/DESIGN.md`
the look and behaviour of the app, `docs/RESEARCH.md` what was tried and what it gave.

## Commands

Everything is built with Clang (from llvm-mingw, `--target=x86_64-pc-windows-msvc`) on top of the Visual Studio headers and
libraries; the code must also compile with `cl /std:c++latest`.

```
python tools/mk.py [preset] targets...    quiet incremental build, prints only problems; default preset: release
python tools/mk.py furl FurlApp           build/release/bin/furl.exe, FurlApp.exe
python tools/mk.py msvc furl engine_test  the same with the Visual Studio compiler
.\build.ps1 [-Preset x] [-Target y]       the same for people, configures and loads the environment
python tools/cxx.py out.exe a.cpp ...     one-off program with the shipping flags, for experiments
python tools/ship.py                      release build into dist\: folder, ZIP file and installer (Inno Setup 6)
.\release.ps1 [-Publish]                  the whole release, see below
```

Presets: `release`, `msvc`, `asan` (the same with AddressSanitizer, for the tests), `trace` (stage tracing), `appdev` (app with
`--selftest` and `--shot`), `ui` (the same on a fake engine with made-up archives, for work on the interface).

Tests are plain programs in `build/<preset>/bin`; all take `--quick`:

```
engine_test [--only GROUP] [--seed N] [folders...]   whole archives through the public API; see main() for the groups
formats_test [--only GROUP] [--without-7zip]         archives of other kinds: made here, by hand, old, hostile and damaged
formats_fuzz [--seconds N] [--seed N]                the same, damaged at random
fuzz_test [--seconds N] [--seed N] [--processors N]  hostile archives with valid checksums, and a system that fails:
                                                     memory, system calls, single pages of mapped files
codec_test, bwt_test, lz_test, quick_test, exe_test  one codec family each
update_test [--online]                               the updater against a pretended GitHub
FurlApp.exe --selftest                               (appdev or ui) drives the real window off screen
installer/test.ps1 [-Update OLD_SETUP]               installs Furl here and removes it again: PATH and right-click menu, or a real
                                                     update from GitHub
```

Performance: wrap every timing run and every program that keeps all processors busy in `python tools/benchlock.py [--limit S]
[--memory GB] -- command`: one at a time on this machine, a little above normal priority, and ended after 90 seconds. It also undoes
the lowest disk and memory priority that programs started from a background session inherit, with which timings mean nothing and
tests seem to hang while the disk is busy.
After changes to a codec, `python tools/same.py build/release/bin/furl.exe build/msvc/bin/furl.exe` checks that both compilers
make the same archives. `FURL_TRACE=log.txt build/trace/bin/furl.exe a x.furl input`, then `python tools/trace.py log.txt`, shows what every
thread did when. `python bench/compare.py input...` compares size, time and memory with 7-Zip and zstd. For small steps
`python bench/ab.py a 9 silesia.tar "old.exe -2" "new.exe -2"` lets builds take turns, the only way to see a few percent on a busy PC.

## How it fits together

`include/furl/furl.hpp` is the only interface of the engine; CLI and app use nothing else. Nothing throws across it.

**Packing** (`src/archive/create.cpp`): scan folders, order files by type and name, cut the stream of contents into groups of
256 MB (192 for the thorough way, if there are several). A first look at every 64 KB (`Survey` in `classify.*`) and sampling for
repeats (`repeats.*`) come first; `-1` and `-2` only look at samples. `encode_group` takes long repeats out and goes on in one of two ways:
- *Direct* (`direct_encoder.cpp`, `-1` and `-2`): the samples decide how everything is cut and coded. Then each block is a single task,
  from the file or the group's memory to the finished payload, the longest first, in memory that the task before has used
  (`memory::Arena`). If a group lies in one big file, nothing reads it as a whole: every task reads its own piece and makes the
  checksum of that part of the file along with it.
- *Thorough* (`thorough_encoder.cpp`, `-3`): lanes (text, tables, programs, samples, stored) run side by side; each is a chain of
  `Pool::each` loops driven by a thread that only waits.

`-2` goes the thorough way, too, with smaller settings (`kStandard`), where that hardly shows in the time: everything if files have 48 KB or
less on average, because to open them takes longer than all else, and else the text if there is no more than 64 MB of it
(`encode_little_text`). Tests change these limits to see all ways at work (`archive::patience`).

`pieces.*` has what both need: cutting, trying samples in several ways (`decide`), payloads, and `Sequence`, which gives finished blocks
their final order and lets `create.cpp` write them while others are still being compressed. Groups overlap (`Flight`): the next one
starts when the current one has hardly more left to begin than there are threads (`RawGroup::nearly_done`).

**Unpacking** (`read.cpp`, `group_decoder.cpp`): blocks are read when their turn comes. If a group lies inside one big file the
results go straight into a mapping of it; one thread touches its pages ahead of the others, and finished parts are let go of while
others are still in work (`Needed`). Otherwise data goes to its file as soon as it is there. The order of work is up to an `Agenda`
(`core/agenda.*`): the longest tasks first, but whatever a finished one leads to before the next long one, and block sorts as soon as an L3
cache has room for their tables; threads with nothing else to do join them. There are no phases with a wait at their end.

**Other kinds of archives** (`src/archive/other`). `Contents` (`contents.*`) is what all opened archives have in common: choosing
files, safe names, writing to disk. `ArchiveImpl` (`read.cpp`) is Furl's own kind; `open.cpp` has the others: `ZipArchive` reads ZIP
itself, `OtherArchive` goes through Windows' libarchive (`library.*`, loaded when needed; GZIP is unpacked by `codec/deflate`),
`BorrowedArchive` through an installed 7-Zip (`seven_zip.*`), which comes first for 7z and RAR. `write.cpp` creates and
changes them. `ParallelPacker` (`pack.*`) lets the library's single-threaded coders work on parts side by side and joins the results.

**Live bytes.** Long repeats are taken out of a group first. Everything behind that (extents, pieces, blocks) counts in *live*
bytes, the ones that are left; `LiveMap` (`index.hpp`) translates to raw positions.

**Codecs** (`src/codec/*`) know nothing about archives. Encoder and decoder of the adaptive ones are one kernel template
with two kinds of `Io`, so that they cannot drift apart. `cdf.hpp` holds the shared models, mixing and rANS coder.

**App** (`src/app`): own small widget toolkit on Direct2D/DirectComposition. `core/app.*` holds the state, `views/` the screens, `mock_engine.cpp`
replaces the engine in the `ui` preset, `dev/` holds the self-test and the screenshot tool.

**Releases and updates** (`src/app/update`, `installer/Furl.iss`, `release.ps1`). The version stands in `furl.hpp` alone; what is
new in it stands in `CHANGELOG.md`, which the app shows. `release.ps1` builds the commit that is checked out in a folder of its own on
the system drive, tests it, and signs a manifest of the installer (version, size, SHA-256) with `keys/update-signing-private.pem`. The app
looks at the newest release on GitHub, trusts nothing but that signature (`key.hpp`), downloads and installs only when told to.

## Rules that are easy to break

- Whoever reads a group's memory holds a copy of `RawGroup::owner` as long as it does, also in threads that count or look at samples:
  after an error or when everybody else is done, nothing else keeps it.
- Buffers are readable `kSlack` bytes past their end, never more; decoders never write past the end of their output, because
  neighbouring pieces are restored by other threads at the same time.
- The archive must be the same whatever the number of threads and whichever compiler (`engine_test --only big` checks the
  first). No decision may depend on timing, thread count, or bytes in the slack. Floating point in codecs: only IEEE operations with one
  possible result, `-ffp-contract=off`, no fused multiply-add.
- Every number that comes from an archive is hostile, even with a valid checksum. New fields need checks in `Index::parse` or in the
  decoder and a mutation in `fuzz_test`.
- `src/codec/exe` is frozen: old side streams must decode to the same bytes (`tests/exe/frozen.inc`). Its detection may change.
- First-touch page faults and memory bandwidth cost as much as the algorithms. Take working memory from a `Stock`, an `Arena` or
  a `PerThread`, and big buffers from `Buffer` (recycled by `core/memory.*`), and give them back as soon as possible. Nothing big in
  plain `thread_local` objects: the system destroys those of all threads one after the other.
- Whatever changes the address space (mapping and unmapping files, big allocations, vectors that grow by megabytes) stops all
  other threads that need a fresh page. Do it once and early, never per block. The trace shows it as stages that are "running"
  much less than 90 % of their time.
- Exceptions from failing disks in mapped files are only caught inside `Pool::each`, `Agenda` and `run_with_disk`, and leave the code in
  between without unwinding: nothing that others wait for (a `std::call_once`, a lock) may be around them. Never write `__try` around
  code without a call the compiler cannot see through: Clang takes a plain copy for something that cannot fail and drops the handler.
- Map files only through `io::File`, `io::View` and `io::Mapping`. They ask which driver runs the disk and leave everything that is not
  NTFS, ReFS, exFAT or FAT by Microsoft unmapped. Never make sections of one file from several threads at once: StableBit DrivePool
  (on the developer's PC) says it is NTFS, loses a lock then, and hangs the whole PC. `engine_test --only unmapped`
  covers the other way. Do not run programs that are being developed on files on such a disk.
- Files that are not mapped are written from front to back (`io::FrontToBack`): a write behind a gap makes NTFS fill it with zeros first.
- `far` and `near` are macros of `windows.h`.
- Never change the key in `src/app/update/key.hpp`, the AppId in `installer/Furl.iss`, or the names and fields of the manifest: copies
  that people have installed know no others and would never be updated again.
- Do not switch on the app's Explorer integration (registry) on a machine you do not own; the self-tests use a pretend registry, only
  `installer/test.ps1` uses the real one, and cleans up.
