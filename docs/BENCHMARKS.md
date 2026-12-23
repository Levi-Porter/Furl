# Benchmarks

Furl 1.0.0 against 7-Zip 26.06 and zstd 1.5.7, measured on 22 December 2026 with `bench/compare.py`.

## In short

- **Size.** At its default level (`-2`) Furl's archives are 7 to 13 % smaller than those of 7-Zip at its strongest setting on three
  of the four inputs, and 0.4 % larger on the fourth, source code. With `-3` they are smaller on all four (1 to 15 %). Packing
  takes a second or less instead of 8 to 60, and unpacking is 6 to 14 times as fast.
- **Speed.** `-1` needs about as long as zstd at its default level, 0.8 to 1.25 times, for archives that are 11 to 34 % smaller. It
  unpacks the large file in half of zstd's time.
- **Not both at once.** No single level is ahead of 7-Zip in size and of zstd in speed. `-2` takes 1.7 to 3.3 times as long to
  pack as zstd's default, and 1.2 to 1.4 times as long to unpack where that is not mostly about creating files.
- **Where zstd stays ahead.** With all threads (`-T0`) or at its own level 1 it packs quicker than any level of Furl, with archives
  that are larger by 12 to 70 %. It also needs far less memory, above all to unpack.
- Unpacking a folder with thousands of files (Python source) is mostly the work of creating them. zstd leaves a tar file there, which
  somebody still has to take apart.

## Conditions

- Ryzen 9 5950X, 64 GB DDR4-2666, NVMe SSD, Windows 11 build 26300, on-access virus scanning off. All programs were limited to one
  of the two halves of the processor: 8 cores with 16 threads and 32 MB of L3 cache.
- Times are for the whole program, from its start to its end, best and middle of all runs. The tools take turns. Inputs are in
  the system's file cache, archives are written to the same disk. Everything unpacked is compared with the original.
- All programs ran a little above normal priority, with normal priority for the disk. The PC was not empty: other programs used
  about five and a half threads, on both halves, at the same time.
- zstd only knows single files. For a folder it gets a tar file that was made beforehand and is not counted in its time.
- zstd's defaults are level 3 and up to 4 threads; `-T0` means all of them. 7-Zip and Furl use all threads by default.
- The slow settings (zstd `-19`, 7-Zip) ran once, `-3` of Furl four times, everything else nine times.

## Silesia, one tar file: 211,948,032 bytes

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 57,295,502 | 27.03 % | 0.271 / 0.301 s | 782 | 0.107 / 0.131 s | 1,976 | 381 / 324 MB |
| Furl -2 (default) | 44,659,599 | 21.07 % | 0.824 / 1.041 s | 257 | 0.274 / 0.389 s | 773 | 1,092 / 625 MB |
| Furl -3 | 43,983,437 | 20.75 % | 2.201 / 2.830 s | 96 | 0.358 / 0.417 s | 593 | 1,290 / 703 MB |
| zstd (default, -3) | 66,218,495 | 31.24 % | 0.329 / 0.352 s | 644 | 0.227 / 0.257 s | 932 | 99 / 11 MB |
| zstd -T0 | 66,218,495 | 31.24 % | 0.196 / 0.272 s | 1,081 | 0.225 / 0.259 s | 942 | 238 / 11 MB |
| zstd -1 | 73,292,288 | 34.58 % | 0.170 / 0.196 s | 1,248 | 0.202 / 0.218 s | 1,048 | 35 / 10 MB |
| zstd -19 -T0 | 52,849,319 | 24.94 % | 21.489 / 21.489 s | 10 | 0.228 / 0.228 s | 930 | 869 / 18 MB |
| 7-Zip (default, -mx5) | 49,610,740 | 23.41 % | 23.107 / 23.107 s | 9 | 0.998 / 0.998 s | 212 | 954 / 271 MB |
| 7-Zip -mx9 | 48,689,328 | 22.97 % | 59.100 / 59.100 s | 4 | 1.691 / 1.691 s | 125 | 2,192 / 270 MB |

## Python source: 101,012,766 bytes in 4,498 files

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 23,764,173 | 23.53 % | 0.154 / 0.204 s | 654 | 0.732 / 0.880 s | 138 | 210 / 178 MB |
| Furl -2 (default) | 20,095,243 | 19.89 % | 0.415 / 0.479 s | 243 | 0.799 / 0.886 s | 126 | 414 / 310 MB |
| Furl -3 | 19,805,298 | 19.61 % | 1.395 / 1.671 s | 72 | 0.799 / 1.042 s | 126 | 722 / 382 MB |
| zstd (default, -3) | 26,581,008 | 26.31 % | 0.124 / 0.157 s | 816 | 0.091 / 0.127 s | 1,105 | 86 / 11 MB |
| zstd -T0 | 26,581,008 | 26.31 % | 0.103 / 0.136 s | 983 | 0.095 / 0.111 s | 1,069 | 161 / 11 MB |
| zstd -1 | 28,729,445 | 28.44 % | 0.072 / 0.097 s | 1,401 | 0.088 / 0.100 s | 1,142 | 30 / 10 MB |
| zstd -19 -T0 | 21,303,153 | 21.09 % | 22.483 / 22.483 s | 4 | 0.201 / 0.201 s | 502 | 480 / 18 MB |
| 7-Zip (default, -mx5) | 20,580,469 | 20.37 % | 30.469 / 30.469 s | 3 | 12.316 / 12.316 s | 8 | 406 / 131 MB |
| 7-Zip -mx9 | 20,022,541 | 19.82 % | 41.588 / 41.588 s | 2 | 10.792 / 10.792 s | 9 | 1,062 / 131 MB |

## Windows programs: 72,140,840 bytes in 7 files

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 20,925,821 | 29.01 % | 0.141 / 0.147 s | 511 | 0.085 / 0.087 s | 853 | 196 / 210 MB |
| Furl -2 (default) | 17,785,433 | 24.65 % | 0.323 / 0.333 s | 223 | 0.111 / 0.124 s | 651 | 384 / 263 MB |
| Furl -3 | 17,506,649 | 24.27 % | 0.970 / 0.975 s | 74 | 0.127 / 0.136 s | 567 | 698 / 324 MB |
| zstd (default, -3) | 31,640,782 | 43.86 % | 0.123 / 0.133 s | 585 | 0.086 / 0.089 s | 838 | 95 / 11 MB |
| zstd -T0 | 31,640,782 | 43.86 % | 0.089 / 0.097 s | 812 | 0.087 / 0.091 s | 833 | 123 / 11 MB |
| zstd -1 | 35,545,284 | 49.27 % | 0.060 / 0.067 s | 1,209 | 0.079 / 0.084 s | 916 | 32 / 10 MB |
| zstd -19 -T0 | 25,546,192 | 35.41 % | 20.377 / 20.377 s | 4 | 0.153 / 0.153 s | 471 | 362 / 17 MB |
| 7-Zip (default, -mx5) | 21,627,039 | 29.98 % | 22.226 / 22.226 s | 3 | 0.836 / 0.836 s | 86 | 405 / 103 MB |
| 7-Zip -mx9 | 20,496,189 | 28.41 % | 21.661 / 21.661 s | 3 | 0.767 / 0.767 s | 94 | 763 / 99 MB |

## Sounds and photographs: 49,878,984 bytes in 106 files

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 31,458,370 | 63.07 % | 0.098 / 0.107 s | 510 | 0.065 / 0.069 s | 764 | 149 / 126 MB |
| Furl -2 (default) | 31,410,064 | 62.97 % | 0.138 / 0.142 s | 360 | 0.066 / 0.068 s | 754 | 161 / 125 MB |
| Furl -3 | 31,400,241 | 62.95 % | 0.298 / 0.320 s | 167 | 0.073 / 0.078 s | 684 | 154 / 122 MB |
| zstd (default, -3) | 41,583,645 | 83.37 % | 0.082 / 0.097 s | 609 | 0.047 / 0.049 s | 1,061 | 105 / 11 MB |
| zstd -T0 | 41,583,645 | 83.37 % | 0.078 / 0.080 s | 641 | 0.047 / 0.051 s | 1,064 | 108 / 11 MB |
| zstd -1 | 42,236,924 | 84.68 % | 0.043 / 0.046 s | 1,156 | 0.044 / 0.045 s | 1,143 | 36 / 10 MB |
| zstd -19 -T0 | 39,431,787 | 79.05 % | 11.139 / 11.139 s | 4 | 0.120 / 0.120 s | 415 | 269 / 17 MB |
| 7-Zip (default, -mx5) | 33,872,533 | 67.91 % | 7.898 / 7.898 s | 6 | 0.907 / 0.907 s | 55 | 345 / 64 MB |
| 7-Zip -mx9 | 33,852,543 | 67.87 % | 7.560 / 7.560 s | 7 | 0.905 / 0.905 s | 55 | 345 / 64 MB |

## All 16 cores

A later run of Silesia without the limit to half of the processor, best of nine. This time the virus scanner was on and other
programs used about a third of the processor, so all times are rather too long.

| | pack | unpack |
|---|---:|---:|
| Furl -1 | 0.190 s | 0.085 s |
| Furl -2 (default) | 0.657 s | 0.224 s |
| Furl -3 | 1.544 s | 0.257 s |
| zstd (default, -3) | 0.265 s | 0.206 s |
| zstd -T0 | 0.158 s | 0.205 s |

With the scanner on, unpacking the 4,498 files of the Python source takes 2.3 s instead of 0.8 s, because it looks at every new file.

## Everyday folders

Smaller collections of one kind of files each, taken from the software on this PC; sizes in bytes. The last two columns say how much
smaller (or larger) Furl's archive is than that of 7-Zip at its strongest setting.

| | files | bytes | Furl -1 | Furl -2 | Furl -3 | 7-Zip -mx9 | -2 | -3 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| C# and PowerShell | 157 | 2,098,827 | 265,775 | 224,179 | 220,931 | 229,499 | 2.3 % smaller | 3.7 % smaller |
| CSS | 108 | 9,131,923 | 209,348 | 134,662 | 128,340 | 153,147 | 12.1 % smaller | 16.2 % smaller |
| JavaScript | 121 | 4,011,044 | 1,067,213 | 877,118 | 856,036 | 879,271 | 0.2 % smaller | 2.6 % smaller |
| JavaScript, more of it | 723 | 25,107,045 | 5,951,383 | 4,531,423 | 4,391,673 | 4,332,611 | 4.6 % larger | 1.4 % larger |
| Text and Markdown | 230 | 7,354,023 | 641,514 | 499,908 | 488,840 | 548,571 | 8.9 % smaller | 10.9 % smaller |
| JSON | 479 | 8,163,413 | 1,313,946 | 1,033,692 | 1,016,169 | 1,029,490 | 0.4 % larger | 1.3 % smaller |
| HTML | 486 | 12,643,329 | 1,251,216 | 922,140 | 939,534 | 1,037,816 | 11.1 % smaller | 9.5 % smaller |
| XML | 164 | 13,867,945 | 998,422 | 772,813 | 770,616 | 890,220 | 13.2 % smaller | 13.4 % smaller |
| C headers | 555 | 32,552,282 | 1,862,677 | 1,134,961 | 1,129,998 | 1,544,813 | 26.5 % smaller | 26.9 % smaller |
| C headers, more of them | 1,086 | 120,104,046 | 6,348,871 | 3,258,060 | 3,218,714 | 4,912,008 | 33.7 % smaller | 34.5 % smaller |
| All of these mixed | 1,105 | 32,158,194 | 3,251,559 | 2,511,714 | 2,475,116 | 2,643,985 | 5.0 % smaller | 6.4 % smaller |

For HTML `-3` is larger than `-2`: both guess on samples whether a block sort or LZ suits a file better, and here the longer look led
to the wrong guess.

## Other settings of 7-Zip

7-Zip can also use PPMd, which is made for text (`-m0=PPMd:o=32:mem=1g`, the best of the three settings tried except for the
programs, where it was `-m0=PPMd -mx9`):

| | 7-Zip -mx9 | 7-Zip PPMd | Furl -2 | Furl -3 |
|---|---:|---:|---:|---:|
| Silesia | 48,689,328 | 47,850,455 | 44,659,599 | 43,983,437 |
| Python source | 20,006,930 | 20,158,009 | 20,095,243 | 19,805,298 |
| Windows programs | 20,496,189 | 21,683,952 | 17,785,433 | 17,506,649 |

On folders with only one kind of file it can be ahead of Furl: by 15 % for XML, 10 % for C headers and 6 % for HTML in the
folders above.

## Archives of other kinds

The same 212 MB (the twelve files of Silesia) with `bench/formats.py`. The library that Furl uses for them has one thread for most
methods; Furl cuts the data into parts, has them packed side by side and joins the results to ordinary archives.

| | size | pack | MB/s | test | MB/s |
|---|---:|---:|---:|---:|---:|
| Furl, Furl fast | 57,211,094 | 0.25 s | 862 | 0.10 s | 2,138 |
| Furl, Furl balanced | 44,554,482 | 0.93 s | 228 | 0.28 s | 763 |
| Furl, Furl maximum | 43,881,891 | 2.19 s | 97 | 0.29 s | 740 |
| ZIP, Furl fast | 75,939,867 | 0.52 s | 405 | 0.16 s | 1,295 |
| ZIP, Furl balanced | 68,279,371 | 0.95 s | 223 | 0.16 s | 1,309 |
| ZIP, Furl maximum | 67,718,452 | 2.08 s | 102 | 0.18 s | 1,146 |
| 7z, Furl fast | 58,798,257 | 3.17 s | 67 | 0.23 s | 920 |
| 7z, Furl balanced | 49,639,400 | 13.66 s | 16 | 0.25 s | 862 |
| 7z, Furl maximum | 48,848,199 | 34.45 s | 6 | 0.58 s | 369 |
| TAR.GZ, Furl fast | 75,955,741 | 0.56 s | 380 | 1.03 s | 206 |
| TAR.GZ, Furl balanced | 68,306,731 | 1.18 s | 180 | 1.07 s | 198 |
| TAR.GZ, Furl maximum | 67,745,290 | 2.21 s | 96 | 0.97 s | 219 |
| TAR.XZ, Furl fast | 58,801,284 | 2.56 s | 83 | 0.51 s | 415 |
| TAR.XZ, Furl balanced | 49,655,120 | 12.13 s | 17 | 0.48 s | 439 |
| TAR.XZ, Furl maximum | 48,848,056 | 45.34 s | 5 | 1.38 s | 153 |
| TAR.ZST, Furl fast | 66,217,093 | 0.23 s | 921 | 0.55 s | 387 |
| TAR.ZST, Furl balanced | 59,184,717 | 1.35 s | 158 | 0.52 s | 406 |
| TAR.ZST, Furl maximum | 54,234,618 | 19.50 s | 11 | 0.75 s | 284 |
| TAR.BZ2, Furl fast | 60,532,012 | 1.57 s | 135 | 3.60 s | 59 |
| TAR.BZ2, Furl balanced | 54,613,724 | 2.08 s | 102 | 5.23 s | 41 |
| TAR.BZ2, Furl maximum | 54,613,724 | 2.05 s | 104 | 5.27 s | 40 |
| ZIP, 7-Zip -mx1 | 70,252,349 | 0.91 s | 232 | 0.89 s | 238 |
| ZIP, 7-Zip -mx5 | 65,636,292 | 4.53 s | 47 | 0.88 s | 241 |
| ZIP, 7-Zip -mx9 | 64,727,105 | 36.24 s | 6 | 0.84 s | 254 |
| 7z, 7-Zip -mx1 | 59,126,531 | 1.11 s | 192 | 0.21 s | 1,017 |
| 7z, 7-Zip -mx5 | 49,597,368 | 27.18 s | 8 | 0.90 s | 237 |
| 7z, 7-Zip -mx9 | 48,688,197 | 68.39 s | 3 | 1.78 s | 119 |

The ZIP files are 4 % larger than those of 7-Zip, which searches harder.

## How to repeat this

```
python tools/benchlock.py --limit 3000 -- python bench/compare.py -n 9 --zstd path\to\zstd.exe silesia.tar folder...
python tools/benchlock.py --limit 3000 -- python bench/formats.py folder
```

Silesia is the usual [corpus](https://sun.aei.polsl.pl/~sdeor/index.php?page=silesia) as one tar file. The Python source is the
source tree of Python 3.12.4 (4,498 files). The Windows programs are 7 files: `7z.dll`, `KernelBase.dll`,
`Windows.UI.Xaml.dll`, `d3d11.dll`, `mshtml.dll`, `ntoskrnl.exe`, `shell32.dll`. Media are 70 sounds without compression and 36
photographs in JPEG. Other data gives other results; pictures, sound and video that are compressed already hardly shrink with any
of them.
