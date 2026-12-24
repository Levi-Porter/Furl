# The port to Rust

Working notes; goes away when the C++ version does. The measure is Furl 1.1.1 in C++: byte-identical archives, the same speed, the
same look. The result replaces it under the same name, format, AppId and update key.

## Wishes that came with it
- Installs into Program Files for the whole PC (admin rights), not into AppData. Copies of 1.0.0 to 1.1.1 in
  `%LOCALAPPDATA%\Programs\Furl` move over; settings stay in the profile.
- The installer registers file associations (`.furl` opens with Furl, ticked) and offers Furl for the other kinds of archives, next to the
  right-click menu (ticked).
- Jobs from the right-click menu get a small window of their own, like 7-Zip's. It shows the result for 1 second and closes (a setting changes
  that: at once, 1, 3, 5 seconds, never). Failures stay open.
- Cancelling was buggy. Known causes: LZMA parts of 16 to 64 MB (7z, TAR.XZ) and Zstandard parts go to the library in one call, which takes up to
  half a minute to notice: feed small steps. Furl's own worst cases were 0.8 s (`-2`) and 1.1 s (`-3`): look more often. The engine is done with
  that: 0.2 s at most, 0.05 s on average (0.8 s for TAR.ZST, whose threads belong to Windows' library). After "Cancel" the
  close button asks once more: it must not. Closing while a job runs must feel immediate.

## Layout
- `crates/furl-engine`: `base` (C++ `core`), `codec`, `archive`, `api.rs` (C++ `furl.hpp`). `crates/furl-cli`: furl.exe. `crates/furl-app`: the app, with
  `--features mock` on a fake engine (`dev/`: pictures and self-test). `crates/furl-tests`: tests from outside, `FURL_TESTS=long` for the thorough ones.
- The C++ tree stays in the branch until everything is ported, then it is deleted.

## Conventions
- Expected failures are `Res<T>` = `Result<T, Fault>` inside the engine (`base/mod.rs`) and `Result<T, Error>` outside. No memory (`memory::take`) and
  texts that the block sort gives up on unwind; `pool::attempt` and the public functions catch that.
- Kernels are `unsafe` with raw pointers like the original; the rest is safe code. Encoder and decoder share one kernel with a trait `Io`.
- `SLACK` readable bytes behind every buffer. `memory::Arena::enter` is unsafe: everything taken in it is given back before the next one.
- Archive names are `String`; what is no valid Unicode in the name of a file becomes U+FFFD. C++ sorted names by UTF-16 units: keep that order.

## Checking against C++
`S:\furl-test\wt` has the C++ 1.1.1 tree with a release build, `furl-test\old\v111.exe` its program. `furl-test\xref` builds the C++
codecs as a DLL (`python build.py`) and a Rust program that runs both and compares bytes and time: `xref bwt|bwtjob|lzp|quick|runs|samples|...
files`, with BLOCK, MOST, LANES, EFFORT, KIND, ROUNDS in the environment. `furl-test\prof` is a sampling profiler: `prof -n 40 program arguments...`,
`-l` for source lines; it needs `_NT_SYMBOL_PATH` to find the names in Rust programs. `tools/check.sh` formats and lints everything. `tools/shots.py new old` compares two folders of pictures.

## State
| Part | State |
|---|---|
| base: memory, pool, agenda, disk failures, topology, trace, hash | done, unit tests |
| codec: all of them (`xref` compares) | done, identical to C++, same speed within 5 % |
| archive | done, archives identical to C++ (`furl-test/tools/alike.py`), same speed |
| archive/other | done, archives identical (`furl-test/tools/others.py`), tests in `crates/furl-tests/tests/formats.rs` |
| cli | done, same output |
| app | done: 149 of 204 pictures (`--shot all`) are identical to those of the C++ `ui` build, the others differ in texts, times and on purpose; self-test: 312 checks with the fake engine, 61 with the real one |
| tests, fuzzer | done: `crates/furl-tests/tests` (`archives`, `codecs`, `formats`, `inside`; `FURL_TESTS=long`), `cargo fuzz` (`src/bin/fuzz`: attacks, codecs, archives, formats). Also run with `--config profile.quick.overflow-checks=true --config profile.quick.debug-assertions=true --target-dir target/checked`. Found and fixed: lost symbols when the lists of the program filter grew twice, reading errors at the start of a GZIP file called damage |
| installer, release script, CI, documents | |
