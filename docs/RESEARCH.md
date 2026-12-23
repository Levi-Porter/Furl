# What was tried

Measured while the format was made, so that nobody has to find it out again. Sizes are relative to the version of that
moment; a percent here is a percent of the archive.

## Text

- The run coder behind the block sort is close to what can be had: a much stronger model (more contexts, two passes) gained
  0.7 %. What PPMd is ahead by on markup and tables with a structure (up to 15 % on XML) comes from contexts that a block
  sort does not have.
- Sorting or LZ is decided for every piece of 2 MB on a sample, with what both really make of it, and a price for changing
  the way (`choose_ways()`).
- Only repeats of 192 bytes and more are taken out before the sort. From shorter ones on the sort would be quicker (up to
  13 % of the time of `-2`), but the result larger.

## LZ

- The coder spends as many bits as LZMA's for the same choice of matches. What counts is the choice.
- A long match is best followed back to where it begins, and one of 17 to 63 bytes also offered to the position where it
  ends (`Finder`, `optimal.cpp`): together 2.3 % at `-2` and 1.6 % at `-3`.
- Several ways per position in the search: 0.26 % at most.
- Exact longest matches for every position: 0.67 % on average at `-3`. Most of that lies more than 64 KB away, and the first
  24 bytes decide. The most promising next step is to let `far.cpp` look at every position with windows of about 6, 8 and
  11 bytes at `-3`.
- Not worth it: a second pass at `-2` (0.1 %), a fourth candidate (0.07 % for 6 % of the time), a table for 16 bytes (0.07 %),
  prices for the low bits of distances (0.25 % for a single kind of file).
- The second pass at `-3` takes almost half of the encoder's time for 0.07 %.
- Nothing but a comparison of what both compilers make finds decisions that depend on the compiler (`tools/same.py`).

## Speed

- With all processors busy, memory decides: tables that fit into the L2 cache, buffers that are used again, and few changes of
  the address space.
- `-2` needs 8 to 9 seconds of processor time for 200 MB, so no single level can be ahead of zstd in speed and of
  7-Zip in size on few cores.
