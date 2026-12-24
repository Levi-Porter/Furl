# Benchmarks

Furl 1.1.0 against 7-Zip 26.06 and zstd 1.5.7, measured on 23 December 2026 with `bench/compare.py`.

Version 1.2.0 was written anew, in Rust. It makes the same archives, and in runs that took turns with 1.1.1 it was as quick at every level and
in both directions. So the numbers were not taken again. Version 1.3.0 looks for repeats in all of an archive, which only makes a difference for more than
256 MB. For the inputs here, which are smaller, sizes stay within 0.2 %; sounds in a tar file get 1.7 % smaller with `-3`. How it does on
a large folder is [below](#a-large-folder-whose-files-have-much-in-common).

## In short

This is about the default level, `-2`, unless it says something else.

- **Folders: ahead of both.** Python's source code, a folder with sounds and photographs and one with Windows programs come out 1, 7 and
  2 % smaller than with 7-Zip at its strongest setting. With eight cores, packing them is 1.9, 1.6 and 1.1 times as fast as with tar and
  zstd at its default, unpacking 1.5, 2.0 and 1.3 times.
- **Large folders whose files have much in common** (since 1.3). 7.3 GB of what a compiler leaves behind come out 3 % smaller than with 7-Zip at its
  default, in a 27th of the time. 7-Zip's strongest setting makes a quarter less of it. `-3` beats that by 11 %, ten times as fast.
- **Smaller folders of one kind of file.** Of eleven, eight come out 2 to 10 % smaller than with 7-Zip, the other three (JavaScript, SVG,
  DLLs) up to 0.5 % larger. All unpack 1.3 to 3 times as fast as with tar and zstd, and all but one (XML) pack faster.
- **A single large file takes many cores.** With 16 of them Silesia is packed and unpacked quicker than by zstd at its default, and comes out
  smaller than with 7-Zip at its strongest. With eight it depends on what else the PC does: level or ahead in the tables below, up to 1.4
  times slower than zstd in a calmer hour.
- **Not for source code in a single tar file.** That comes out 10 % larger than with 7-Zip. As a folder it does not, and with `-3` neither.
- **Where zstd stays ahead.** It has quicker settings (`-T0`, `-1`) that beat `-2` on large files, for archives that are larger by 20 to 80 %,
  and it needs far less memory.
- **Smallest.** `-3` is 2 to 15 % smaller than 7-Zip's strongest setting on all four, and 31 to 52 times as quick to pack.

## Conditions

- Ryzen 9 5950X (16 cores, 32 threads), 64 GB DDR4-2666, NVMe SSDs, Windows 11 build 26300, on-access virus scanning on. Most tables were
  made with one half of the processor: 8 cores with 16 threads and 32 MB of L3 cache.
- The PC was not empty: other programs kept a good part of it busy, with low priority. That costs all of them time, and not always the same.
- Times are for the whole program, from its start to its end, best and middle of all runs. The tools take turns. Inputs are in
  the system's file cache, archives are written to the same disk. Everything unpacked is compared with the original.
- All programs ran a little above normal priority, with normal priority for the disk.
- zstd only knows single files. For folders it is connected to the `tar.exe` of Windows by a pipe, `tar | zstd` and `zstd | tar`, which is how it
  is used for them. Tar reads and writes one file after the other, and a virus scanner looks at each of them. Without one it would lose less.
- zstd's defaults are level 3 and up to 4 threads; `-T0` means all of them. 7-Zip and Furl use all threads by default.
- The slow settings (zstd `-19`, 7-Zip) ran once, `-3` of Furl four times, everything else nine times.

## Folders, with eight cores

**Python source: 101,012,766 bytes in 4,498 files**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 23,850,000 | 23.61 % | 0.308 / 0.362 s | 328 | 2.383 / 2.816 s | 42 | 226 / 164 MB |
| **Furl -2** (default) | 19,789,677 | 19.59 % | 0.758 / 0.988 s | 133 | 1.988 / 2.599 s | 51 | 782 / 317 MB |
| Furl -3 | 19,692,264 | 19.49 % | 1.310 / 1.458 s | 77 | 2.191 / 2.621 s | 46 | 733 / 346 MB |
| tar + zstd (default, -3) | 26,524,471 | 26.26 % | 1.441 / 1.562 s | 70 | 2.920 / 3.441 s | 35 | 81 / 16 MB |
| tar + zstd -T0 | 26,524,471 | 26.26 % | 1.533 / 1.685 s | 66 | 2.948 / 3.415 s | 34 | 127 / 16 MB |
| tar + zstd -1 | 28,483,612 | 28.20 % | 1.444 / 1.506 s | 70 | 2.937 / 3.319 s | 34 | 34 / 15 MB |
| tar + zstd -19 -T0 | 21,076,453 | 20.87 % | 24.881 / 24.881 s | 4 | 2.997 / 2.997 s | 34 | 480 / 22 MB |
| 7-Zip (default, -mx5) | 20,579,551 | 20.37 % | 30.302 / 30.302 s | 3 | 4.585 / 4.585 s | 22 | 405 / 130 MB |
| 7-Zip -mx9 | 20,021,623 | 19.82 % | 40.447 / 40.447 s | 2 | 5.370 / 5.370 s | 19 | 1,061 / 130 MB |

**Windows programs: 72,140,840 bytes in 7 files**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 21,094,661 | 29.24 % | 0.185 / 0.214 s | 390 | 0.113 / 0.160 s | 636 | 252 / 193 MB |
| **Furl -2** (default) | 20,075,028 | 27.83 % | 0.242 / 0.276 s | 298 | 0.156 / 0.194 s | 461 | 257 / 248 MB |
| Furl -3 | 17,487,063 | 24.24 % | 0.864 / 0.988 s | 83 | 0.179 / 0.191 s | 404 | 627 / 331 MB |
| tar + zstd (default, -3) | 31,680,150 | 43.91 % | 0.261 / 0.275 s | 277 | 0.209 / 0.227 s | 345 | 99 / 16 MB |
| tar + zstd -T0 | 31,680,150 | 43.91 % | 0.230 / 0.260 s | 314 | 0.195 / 0.216 s | 370 | 117 / 16 MB |
| tar + zstd -1 | 35,558,220 | 49.29 % | 0.167 / 0.183 s | 431 | 0.215 / 0.229 s | 335 | 34 / 15 MB |
| tar + zstd -19 -T0 | 25,517,684 | 35.37 % | 23.890 / 23.890 s | 3 | 0.362 / 0.362 s | 199 | 368 / 22 MB |
| 7-Zip (default, -mx5) | 21,627,040 | 29.98 % | 26.358 / 26.358 s | 3 | 1.128 / 1.128 s | 64 | 404 / 103 MB |
| 7-Zip -mx9 | 20,496,190 | 28.41 % | 26.559 / 26.559 s | 3 | 1.081 / 1.081 s | 67 | 763 / 98 MB |

**Sounds and photographs: 49,878,984 bytes in 106 files**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 31,512,280 | 63.18 % | 0.119 / 0.129 s | 420 | 0.094 / 0.101 s | 529 | 165 / 99 MB |
| **Furl -2** (default) | 31,451,557 | 63.06 % | 0.119 / 0.131 s | 419 | 0.092 / 0.103 s | 543 | 162 / 91 MB |
| Furl -3 | 31,351,105 | 62.85 % | 0.282 / 0.298 s | 177 | 0.095 / 0.108 s | 524 | 211 / 96 MB |
| tar + zstd (default, -3) | 41,576,622 | 83.35 % | 0.190 / 0.212 s | 262 | 0.180 / 0.201 s | 277 | 91 / 16 MB |
| tar + zstd -T0 | 41,576,622 | 83.35 % | 0.194 / 0.208 s | 258 | 0.189 / 0.214 s | 264 | 92 / 16 MB |
| tar + zstd -1 | 42,045,929 | 84.30 % | 0.141 / 0.163 s | 355 | 0.182 / 0.222 s | 274 | 34 / 15 MB |
| tar + zstd -19 -T0 | 39,444,817 | 79.08 % | 15.463 / 15.463 s | 3 | 0.229 / 0.229 s | 218 | 274 / 22 MB |
| 7-Zip (default, -mx5) | 33,872,485 | 67.91 % | 10.439 / 10.439 s | 5 | 1.282 / 1.282 s | 39 | 344 / 63 MB |
| 7-Zip -mx9 | 33,852,495 | 67.87 % | 10.673 / 10.673 s | 5 | 1.111 / 1.111 s | 45 | 344 / 63 MB |

A larger one, the library folder of an installed Python with packages: 835 MB in 21,739 files, half of it programs. Best of three runs.

| | size | pack | memory |
|---|---:|---:|---:|
| **Furl -2** (default) | 131,186,531 | 6.0 s | 2.3 GB |
| Furl -3 | 130,383,415 | 7.1 s | 2.5 GB |
| tar + zstd | 218,137,364 | 12.8 s | 0.1 GB |
| 7-Zip -mx9 | 137,992,403 | 146 s | |

## Single files, with eight cores

**Silesia, one tar file: 211,948,032 bytes**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 57,562,229 | 27.16 % | 0.209 / 0.247 s | 1,015 | 0.133 / 0.197 s | 1,598 | 241 / 245 MB |
| **Furl -2** (default) | 48,474,616 | 22.87 % | 0.382 / 0.475 s | 555 | 0.270 / 0.306 s | 786 | 407 / 395 MB |
| Furl -3 | 44,017,409 | 20.77 % | 1.733 / 1.797 s | 122 | 0.334 / 0.345 s | 635 | 1,249 / 668 MB |
| zstd (default, -3) | 66,218,492 | 31.24 % | 0.469 / 0.510 s | 452 | 0.384 / 0.396 s | 552 | 99 / 11 MB |
| zstd -T0 | 66,218,492 | 31.24 % | 0.276 / 0.315 s | 767 | 0.386 / 0.413 s | 548 | 242 / 11 MB |
| zstd -1 | 73,292,293 | 34.58 % | 0.243 / 0.278 s | 874 | 0.293 / 0.326 s | 724 | 34 / 9 MB |
| zstd -19 -T0 | 52,849,006 | 24.93 % | 33.540 / 33.540 s | 6 | 0.645 / 0.645 s | 328 | 868 / 17 MB |
| 7-Zip (default, -mx5) | 49,610,026 | 23.41 % | 39.057 / 39.057 s | 5 | 1.626 / 1.626 s | 130 | 954 / 270 MB |
| 7-Zip -mx9 | 48,690,074 | 22.97 % | 89.441 / 89.441 s | 2 | 2.636 / 2.636 s | 80 | 2,191 / 269 MB |

In a calmer hour of the same day zstd's default took 0.29 / 0.43 s to pack this and 0.21 / 0.32 s to unpack it, Furl's `-2` 0.37 / 0.39 s and
0.25 / 0.27 s.

The three folders from above as tar files. All programs get the same ones. 7-Zip makes 20,099,252, 23,603,602 and 35,877,977 bytes of them at
`-mx9`.

**Python source: 104,684,032 bytes**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 24,701,700 | 23.60 % | 0.113 / 0.122 s | 928 | 0.071 / 0.081 s | 1,474 | 132 / 143 MB |
| **Furl -2** (default) | 22,092,933 | 21.10 % | 0.252 / 0.263 s | 416 | 0.159 / 0.185 s | 660 | 346 / 214 MB |
| Furl -3 | 19,924,090 | 19.03 % | 1.264 / 1.299 s | 83 | 0.176 / 0.204 s | 594 | 749 / 347 MB |
| zstd (default, -3) | 26,524,475 | 25.34 % | 0.221 / 0.239 s | 474 | 0.186 / 0.194 s | 563 | 87 / 11 MB |
| zstd -T0 | 26,524,475 | 25.34 % | 0.155 / 0.171 s | 677 | 0.183 / 0.195 s | 571 | 155 / 11 MB |
| zstd -1 | 28,483,538 | 27.21 % | 0.131 / 0.136 s | 798 | 0.164 / 0.176 s | 639 | 31 / 9 MB |

**Windows programs: 72,146,432 bytes**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 20,915,983 | 28.99 % | 0.144 / 0.170 s | 500 | 0.107 / 0.154 s | 677 | 159 / 111 MB |
| **Furl -2** (default) | 19,854,909 | 27.52 % | 0.215 / 0.237 s | 335 | 0.143 / 0.167 s | 505 | 181 / 162 MB |
| Furl -3 | 17,494,344 | 24.25 % | 0.776 / 0.897 s | 93 | 0.164 / 0.178 s | 439 | 654 / 289 MB |
| zstd (default, -3) | 31,680,151 | 43.91 % | 0.207 / 0.229 s | 348 | 0.168 / 0.180 s | 429 | 97 / 11 MB |
| zstd -T0 | 31,680,151 | 43.91 % | 0.148 / 0.225 s | 489 | 0.169 / 0.183 s | 428 | 123 / 10 MB |
| zstd -1 | 35,558,194 | 49.29 % | 0.120 / 0.121 s | 603 | 0.143 / 0.156 s | 503 | 31 / 9 MB |

**Sounds and photographs: 49,899,520 bytes**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 32,909,186 | 65.95 % | 0.102 / 0.124 s | 491 | 0.080 / 0.091 s | 622 | 133 / 82 MB |
| **Furl -2** (default) | 32,716,098 | 65.56 % | 0.115 / 0.131 s | 432 | 0.082 / 0.108 s | 607 | 115 / 92 MB |
| Furl -3 | 32,400,141 | 64.93 % | 0.693 / 0.714 s | 72 | 0.219 / 0.222 s | 228 | 272 / 129 MB |
| zstd (default, -3) | 41,576,626 | 83.32 % | 0.158 / 0.178 s | 315 | 0.087 / 0.093 s | 572 | 98 / 11 MB |
| zstd -T0 | 41,576,626 | 83.32 % | 0.129 / 0.141 s | 387 | 0.087 / 0.095 s | 573 | 107 / 11 MB |
| zstd -1 | 42,045,933 | 84.26 % | 0.070 / 0.079 s | 708 | 0.076 / 0.081 s | 660 | 35 / 9 MB |

## Silesia, with 16 cores

31 of the 32 logical processors, some hours before 1.1.0 was finished. What changed after that does not concern this file at `-1` and `-2`; `-3` takes
a quarter less time since.

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 57,562,213 | 27.16 % | 0.161 / 0.169 s | 1,314 | 0.095 / 0.102 s | 2,222 | 248 / 279 MB |
| **Furl -2** (default) | 48,479,513 | 22.87 % | 0.276 / 0.294 s | 768 | 0.175 / 0.206 s | 1,212 | 561 / 462 MB |
| zstd (default, -3) | 66,218,492 | 31.24 % | 0.450 / 0.517 s | 471 | 0.347 / 0.391 s | 611 | 99 / 11 MB |
| zstd -T0 | 66,218,492 | 31.24 % | 0.267 / 0.288 s | 795 | 0.321 / 0.419 s | 660 | 243 / 11 MB |
| zstd -1 | 73,292,293 | 34.58 % | 0.222 / 0.248 s | 956 | 0.293 / 0.329 s | 722 | 35 / 10 MB |
| zstd -19 -T0 | 52,849,006 | 24.93 % | 36.107 / 36.107 s | 6 | 0.402 / 0.402 s | 528 | 869 / 18 MB |
| 7-Zip (default, -mx5) | 49,610,026 | 23.41 % | 27.256 / 27.256 s | 8 | 0.975 / 0.975 s | 217 | 954 / 271 MB |
| 7-Zip -mx9 | 48,690,074 | 22.97 % | 98.594 / 98.594 s | 2 | 2.733 / 2.733 s | 78 | 2,192 / 270 MB |

## A large folder whose files have much in common

Furl 1.3.0, on 24 December 2026, all 16 cores with 32 threads. The folder of a Rust project with all that the compiler had left there: libraries,
programs, debug information and caches, many of them twice or three times in different versions. **7,349,639,776 bytes in 13,847 files.** Furl four runs (`-3` two),
zstd two, its `-19` and 7-Zip one.

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 1,386,058,139 | 18.86 % | 3.888 / 3.904 s | 1,890 | 6.014 / 7.248 s | 1,222 | 1,876 / 1,817 MB |
| **Furl -2** (default) | 1,223,647,961 | 16.65 % | 5.215 / 5.282 s | 1,409 | 6.670 / 6.962 s | 1,102 | 2,346 / 2,574 MB |
| Furl -3 | 795,641,994 | 10.83 % | 23.185 / 23.289 s | 317 | 8.544 / 9.078 s | 860 | 3,975 / 3,841 MB |
| tar + zstd (default, -3) | 2,084,229,722 | 28.36 % | 19.955 / 21.125 s | 368 | 19.136 / 21.532 s | 384 | 136 / 17 MB |
| tar + zstd -T0 | 2,084,229,722 | 28.36 % | 18.006 / 20.311 s | 408 | 19.842 / 20.416 s | 370 | 237 / 17 MB |
| tar + zstd -1 | 2,311,199,947 | 31.45 % | 17.595 / 18.505 s | 418 | 18.854 / 18.988 s | 390 | 73 / 15 MB |
| tar + zstd -19 -T0 | 1,610,257,188 | 21.91 % | 265.366 / 265.366 s | 28 | 24.202 / 24.202 s | 304 | 2,275 / 23 MB |
| 7-Zip (default, -mx5) | 1,259,672,718 | 17.14 % | 145.137 / 145.137 s | 51 | 21.726 / 21.726 s | 338 | 8,175 / 5,177 MB |
| 7-Zip -mx9 | 897,151,653 | 12.21 % | 251.808 / 251.808 s | 29 | 17.379 / 17.379 s | 423 | 43,735 / 7,830 MB |

Furl 1.2.0 made 1,845,764,132, 1,595,685,193 and 1,041,054,756 bytes of it, and took a little longer. zstd can look farther back when told to:
`-19 --long=31` makes 948,107,237 bytes of the tar file, in 314 s.

## Everyday folders

Smaller collections of one kind of files each, taken from the software on this PC; sizes in bytes. The columns with a percentage say how
much smaller (or larger) Furl's archive is than that of 7-Zip at its strongest setting, the last two compare the times of `-2` with those of tar
and zstd at its default. Best of five runs with eight cores.

| | files | bytes | Furl -1 | Furl -2 | Furl -3 | 7-Zip -mx9 | -2 | -3 | pack: Furl / zstd | unpack: Furl / zstd |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| C# and PowerShell | 547 | 6,002,500 | 932,639 | 674,471 | 667,798 | 704,275 | 4.2 % smaller | 5.2 % smaller | 0.20 / 0.34 s | 0.60 / 0.80 s |
| CSS | 363 | 10,039,343 | 455,256 | 322,046 | 318,560 | 329,662 | 2.3 % smaller | 3.4 % smaller | 0.14 / 0.17 s | 0.21 / 0.34 s |
| JavaScript | 1,022 | 30,153,455 | 7,126,387 | 5,536,554 | 5,503,090 | 5,520,715 | 0.3 % larger | 0.3 % smaller | 0.29 / 0.40 s | 0.27 / 0.76 s |
| Text and Markdown | 3,060 | 12,066,214 | 2,492,960 | 2,030,560 | 2,013,578 | 2,082,010 | 2.5 % smaller | 3.3 % smaller | 0.33 / 0.93 s | 0.70 / 1.90 s |
| JSON | 590 | 12,067,875 | 1,845,818 | 1,370,629 | 1,363,702 | 1,398,722 | 2.0 % smaller | 2.5 % smaller | 0.20 s | 0.34 s |
| HTML | 755 | 15,022,991 | 2,159,457 | 1,686,906 | 1,668,134 | 1,766,551 | 4.5 % smaller | 5.6 % smaller | 0.21 / 0.33 s | 0.24 / 0.63 s |
| XML | 178 | 21,171,105 | 1,455,416 | 1,063,590 | 1,063,730 | 1,177,964 | 9.7 % smaller | 9.7 % smaller | 0.13 / 0.12 s | 0.09 / 0.20 s |
| C headers | 3,046 | 59,825,343 | 5,715,981 | 4,253,571 | 4,196,895 | 4,488,612 | 5.2 % smaller | 6.5 % smaller | 0.42 / 0.91 s | 0.71 / 2.14 s |
| Python | 1,229 | 20,045,051 | 3,819,944 | 3,089,847 | 3,051,555 | 3,166,544 | 2.4 % smaller | 3.6 % smaller | 0.23 / 0.37 s | 0.23 / 0.70 s |
| SVG | 1,030 | 6,000,020 | 1,717,689 | 1,326,269 | 1,314,916 | 1,319,076 | 0.5 % larger | 0.3 % smaller | 0.15 / 0.22 s | 0.23 / 0.50 s |
| Libraries (DLL) | 31 | 43,402,360 | 9,994,930 | 9,088,493 | 7,742,646 | 9,054,616 | 0.4 % larger | 14.5 % smaller | 0.12 / 0.14 s | 0.08 / 0.11 s |

All together, `-2` is 1.8 % smaller than 7-Zip and `-3` 6.8 %. The `tar.exe` of Windows gives up on the JSON files: some of their names are Czech,
Chinese and Korean.

## Since version 1.0

Best of seven runs with eight cores, at `-2`:

| | 1.0.0: size | pack | unpack | 1.1.0: size | pack | unpack |
|---|---:|---:|---:|---:|---:|---:|
| Silesia, one tar file | 44,659,397 | 0.903 s | 0.313 s | 48,474,614 | 0.387 s | 0.262 s |
| Python source | 20,094,741 | 0.695 s | 0.810 s | 19,789,677 | 0.765 s | 0.818 s |
| Windows programs | 17,785,435 | 0.356 s | 0.152 s | 20,075,028 | 0.211 s | 0.132 s |
| Sounds and photographs | 31,410,012 | 0.167 s | 0.074 s | 31,451,559 | 0.104 s | 0.073 s |

And at `-3`:

| | 1.0.0: size | pack | unpack | 1.1.0: size | pack | unpack |
|---|---:|---:|---:|---:|---:|---:|
| Silesia, one tar file | 43,978,583 | 2.539 s | 0.357 s | 44,017,411 | 1.908 s | 0.378 s |
| Python source | 19,804,790 | 1.457 s | 0.808 s | 19,692,264 | 1.191 s | 0.792 s |
| Windows programs | 17,506,651 | 1.088 s | 0.151 s | 17,487,063 | 0.718 s | 0.143 s |
| Sounds and photographs | 31,400,189 | 0.474 s | 0.090 s | 31,351,105 | 0.256 s | 0.076 s |

## Other settings of 7-Zip

7-Zip can also use PPMd, which is made for text (`-m0=PPMd:o=32:mem=1g`, the best of the three settings tried except for the
programs, where it was `-m0=PPMd -mx9`):

| | 7-Zip -mx9 | 7-Zip PPMd | Furl -2 | Furl -3 |
|---|---:|---:|---:|---:|
| Silesia | 48,689,328 | 47,850,455 | 48,474,616 | 44,017,409 |
| Python source | 20,006,930 | 20,158,009 | 19,789,677 | 19,692,264 |
| Windows programs | 20,496,189 | 21,683,952 | 20,075,028 | 17,487,063 |

On folders with only one kind of file it can be ahead of Furl by more, above all for XML, C headers and HTML.

## Archives of other kinds

The same 212 MB (the twelve files of Silesia) with `bench/formats.py`, measured with version 1.0.0 on eight cores. The library that Furl uses for them has one thread for most
methods; Furl cuts the data into parts, has them packed side by side and joins the results to ordinary archives.

| | size | pack | MB/s | test | MB/s |
|---|---:|---:|---:|---:|---:|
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
