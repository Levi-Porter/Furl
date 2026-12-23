"""Programs that let Furl fail on purpose, one place after the other. This builds them and says how to use them.

    python tests/faults/build.py PROJECT alloc.cpp|faults.cpp|agenda.cpp [PRESET]

makes alloc.exe ... in the current folder from the libraries in PROJECT/build/PRESET (default: release), which have to be
there: python tools/mk.py furl_engine. Run the programs in an empty folder on a disk that Windows itself drives (C:, not a
DrivePool volume), through tools/benchlock.py. They print a line for every place where the engine crashes, ends the
program, hangs or is wrong, and a summary in the end. Worth doing after changes to how threads, memory or files are used.

alloc.exe FIRST STEP LEVEL SECONDS create|update|open|test|read|part|extract|some
    Counts the allocations of a call, then repeats it and lets number FIRST fail, FIRST + STEP and so on. Big buffers have
    an allocator of their own: build the engine with FURL_PLAIN_MEMORY to let them fail as well.
faults.exe create|update|open|test|read|extract|some FIRST SECONDS [NEVER_MAP [secret|-]]
    The same with calls into the system: files, mappings, threads, folder listings. NEVER_MAP = 1: as on disks whose files
    are not mapped.
faults.exe MODE FIRST SECONDS 0 - read|write VIEW STEP
    The same with pages: number FIRST, FIRST + STEP ... of the VIEWth mapping for reading or writing cannot be read or
    written.
    Environment: LEVEL = 0 to 3, LARGE_FILES = 1 or MUCH_TEXT = 1 (LEVEL 2 as with large files, or
    with a lot of text in them; also for alloc.exe), THREADS, BIG = 1 (one file of
    20 MB that is packed from where it lies), DELAY = microseconds after which the page goes bad at the latest.
    ARCHIVE = a.zip, a.7z, a.tar.gz ... for alloc.exe and faults.exe: an archive of that kind.
agenda.exe SECONDS SEED [reuse]
    core/agenda.* with errors, page errors and failing allocations in every place; reuse: the same agenda again after an
    error.

To test many groups in flight, set kGroupSize in src/archive/create.cpp to 1 MB in a copy of the project.
"""
import os, subprocess, sys

if len(sys.argv) < 3:
    sys.exit(__doc__)
project, source = os.path.abspath(sys.argv[1]), sys.argv[2]
libs = os.path.join(project, "build", sys.argv[3] if len(sys.argv) > 3 else "release", "src")
names = ("archive/furl_engine.lib", "codec/furl_codec.lib", "codec/bwt/furl_bwt.lib", "codec/exe/furl_exe.lib", "core/furl_core.lib")
sys.exit(subprocess.run([sys.executable, os.path.join(project, "tools", "cxx.py"), os.path.splitext(os.path.basename(source))[0] + ".exe", source,
                         *(os.path.join(libs, n) for n in names), "-lbcrypt", "-ladvapi32", "-loleaut32", "-ldelayimp"]).returncode)
