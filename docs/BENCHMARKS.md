# Benchmarks

Furl 1.4.0 against 7-Zip 26.06 and zstd 1.5.7, measured on 24 December 2026 with `bench/compare.py`. `bench/chart.py` draws the chart in the README from the same numbers and writes
the tables here; they are in `docs/benchmarks.json`.

## In short

- **Balanced** (`-2`, the default level). Python's source code, Silesia, Windows programs, sounds and photographs come out 12, 0.4, 2 and 7 % smaller than with 7-Zip at its strongest setting, and packages that are packed already 40 %. That takes
  0.1 to 4 seconds instead of 6 to 77. zstd at its default needs 1.3 times as long for Silesia, twice as long for the large folder, 1.1 to 1.5 times for the smaller folders of programs and media, and a sixth less for the source code. Furl unpacks all of
  these 1.2 to 2.7 times as fast.
- **Files that are packed already take time.** To open packages and to make them again takes Furl six and three times as long as zstd, which gets 9 % out of them. Furl gets 47 %, and 58 at Maximum.
- **Large folders whose files have much in common.** 7.3 GB of what a compiler leaves behind come out 3 % smaller than with 7-Zip at its default, in a 20th of the time. 7-Zip's strongest setting makes 27 % less of it. Maximum beats that
  by 13 %, eight times as fast.
- **Maximum** (`-3`) is 7 to 52 % smaller than 7-Zip's strongest setting on all of them, and 6 to 60 times as quick to pack.
- **Fast** (`-1`) is smaller than zstd at its default on all of them, and 1.1 to 5 times as fast in both directions, for folders at least 1.3 times.
- **Not for source code in a single tar file at Balanced.** That comes out 10 % larger than with 7-Zip. As a folder it does not, and with Maximum neither.
- **Where zstd stays ahead.** It has quicker settings (`-T0`, `-1`) that beat Balanced on large files, for archives that are larger by 20 to 80 %, and it needs far less memory.

## Conditions

- Ryzen 9 5950X (16 cores, 32 threads), 64 GB DDR4-2666, NVMe SSDs, Windows 11 build 26300, on-access virus scanning on.
- The PC was not empty, but had little else to do. The tools take turns, so that such things concern all of them.
- Times are for the whole program, from its start to its end, best and middle of all runs. Inputs are in the system's file cache, archives are written to the same disk. Everything
  unpacked is compared with the original.
- All programs ran a little above normal priority, with normal priority for the disk.
- zstd only knows single files. For folders it is connected to the `tar.exe` of Windows by a pipe, `tar | zstd` and `zstd | tar`, which is how it is used for them. Tar reads and writes one
  file after the other, and a virus scanner looks at each of them. Without one it would lose less.
- zstd's defaults are level 3 and up to 4 threads; `-T0` means all of them. 7-Zip and Furl use all threads by default.
- The slow settings (zstd `-19`, 7-Zip) ran once, `-3` of Furl four times, everything else nine times. For the large folder it was two runs, and one of `-3` and the slow ones.

## Folders

### Python's source code

Nearly nine tenths of it are text. 5 MB are packed already (wheels, icons, pictures), and Furl opens them.

<!-- numbers: py -->
**101,012,766 bytes in 4,498 files**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 23,850,868 | 23.61 % | 0.131 / 0.152 s | 771 | 0.757 / 0.918 s | 133 | 271 / 192 MB |
| **Furl -2** (default) | 17,666,365 | 17.49 % | 0.823 / 0.961 s | 123 | 0.813 / 1.091 s | 124 | 1,048 / 562 MB |
| Furl -3 | 17,546,027 | 17.37 % | 1.346 / 1.489 s | 75 | 0.917 / 1.051 s | 110 | 1,228 / 551 MB |
| tar + zstd (default, -3) | 26,524,471 | 26.26 % | 0.698 / 0.815 s | 145 | 1.608 / 1.840 s | 63 | 82 / 16 MB |
| tar + zstd -T0 | 26,524,471 | 26.26 % | 0.732 / 0.829 s | 138 | 1.651 / 2.087 s | 61 | 127 / 16 MB |
| tar + zstd -1 | 28,483,612 | 28.20 % | 0.686 / 0.738 s | 147 | 1.570 / 1.817 s | 64 | 33 / 15 MB |
| tar + zstd -19 -T0 | 21,076,453 | 20.87 % | 22.020 / 22.020 s | 5 | 2.490 / 2.490 s | 41 | 480 / 23 MB |
| 7-Zip (default, -mx5) | 20,579,551 | 20.37 % | 29.069 / 29.069 s | 3 | 3.564 / 3.564 s | 28 | 405 / 130 MB |
| 7-Zip -mx9 | 20,021,623 | 19.82 % | 36.974 / 36.974 s | 3 | 3.538 / 3.538 s | 29 | 1,061 / 130 MB |
<!-- end -->

### Windows programs

<!-- numbers: x64 -->
**72,140,840 bytes in 7 files**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 21,056,825 | 29.19 % | 0.113 / 0.119 s | 638 | 0.069 / 0.074 s | 1,046 | 334 / 270 MB |
| **Furl -2** (default) | 20,040,080 | 27.78 % | 0.140 / 0.157 s | 515 | 0.088 / 0.090 s | 820 | 354 / 349 MB |
| Furl -3 | 17,486,242 | 24.24 % | 0.592 / 0.623 s | 122 | 0.134 / 0.140 s | 538 | 712 / 375 MB |
| tar + zstd (default, -3) | 31,680,150 | 43.91 % | 0.151 / 0.174 s | 478 | 0.110 / 0.126 s | 656 | 99 / 16 MB |
| tar + zstd -T0 | 31,680,150 | 43.91 % | 0.166 / 0.175 s | 435 | 0.114 / 0.120 s | 633 | 114 / 16 MB |
| tar + zstd -1 | 35,558,220 | 49.29 % | 0.125 / 0.139 s | 577 | 0.114 / 0.124 s | 633 | 34 / 15 MB |
| tar + zstd -19 -T0 | 25,517,684 | 35.37 % | 18.811 / 18.811 s | 4 | 0.148 / 0.148 s | 487 | 368 / 22 MB |
| 7-Zip (default, -mx5) | 21,627,040 | 29.98 % | 20.877 / 20.877 s | 3 | 0.760 / 0.760 s | 95 | 404 / 103 MB |
| 7-Zip -mx9 | 20,496,190 | 28.41 % | 16.167 / 16.167 s | 4 | 0.668 / 0.668 s | 108 | 763 / 98 MB |
<!-- end -->

### Sounds and photographs

<!-- numbers: media -->
**49,878,984 bytes in 106 files**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 31,555,833 | 63.26 % | 0.082 / 0.103 s | 608 | 0.053 / 0.058 s | 941 | 216 / 139 MB |
| **Furl -2** (default) | 31,495,080 | 63.14 % | 0.079 / 0.087 s | 631 | 0.057 / 0.060 s | 875 | 202 / 142 MB |
| Furl -3 | 31,331,389 | 62.81 % | 0.199 / 0.218 s | 251 | 0.060 / 0.068 s | 831 | 247 / 109 MB |
| tar + zstd (default, -3) | 41,576,622 | 83.35 % | 0.117 / 0.142 s | 426 | 0.109 / 0.120 s | 458 | 91 / 16 MB |
| tar + zstd -T0 | 41,576,622 | 83.35 % | 0.121 / 0.138 s | 412 | 0.110 / 0.124 s | 453 | 100 / 16 MB |
| tar + zstd -1 | 42,045,929 | 84.30 % | 0.091 / 0.111 s | 548 | 0.110 / 0.120 s | 453 | 34 / 15 MB |
| tar + zstd -19 -T0 | 39,444,817 | 79.08 % | 9.195 / 9.195 s | 5 | 0.134 / 0.134 s | 372 | 275 / 22 MB |
| 7-Zip (default, -mx5) | 33,872,485 | 67.91 % | 5.821 / 5.821 s | 9 | 0.820 / 0.820 s | 61 | 344 / 63 MB |
| 7-Zip -mx9 | 33,852,495 | 67.87 % | 6.158 / 6.158 s | 8 | 0.816 / 0.816 s | 61 | 344 / 63 MB |
<!-- end -->

## Files that are packed already

Packages from the public registries: 60 for .NET (nupkg), 119 for Java (jar) and 213 for Rust (crate). The first two are ZIP files, the last ones TAR files packed with GZIP. Since version 1.4 Furl opens them, packs their
873 MB of contents, and makes the very same packages again when it unpacks. That takes time: it has to find out what zlib or another packer did with all of it.

<!-- numbers: packages -->
**259,973,188 bytes in 392 files**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 231,838,068 | 89.18 % | 0.230 / 0.250 s | 1,130 | 0.154 / 0.174 s | 1,688 | 705 / 543 MB |
| **Furl -2** (default) | 136,545,905 | 52.52 % | 3.766 / 3.924 s | 69 | 1.786 / 1.841 s | 146 | 2,743 / 1,245 MB |
| Furl -3 | 110,398,126 | 42.47 % | 6.493 / 6.724 s | 40 | 2.085 / 2.200 s | 125 | 3,165 / 1,835 MB |
| tar + zstd (default, -3) | 236,523,063 | 90.98 % | 0.603 / 0.685 s | 431 | 0.587 / 0.667 s | 443 | 102 / 16 MB |
| tar + zstd -T0 | 236,523,063 | 90.98 % | 0.554 / 0.629 s | 469 | 0.557 / 0.649 s | 467 | 203 / 16 MB |
| tar + zstd -1 | 244,791,486 | 94.16 % | 0.531 / 0.602 s | 490 | 0.583 / 0.641 s | 446 | 34 / 15 MB |
| tar + zstd -19 -T0 | 228,584,722 | 87.93 % | 15.230 / 15.230 s | 17 | 0.577 / 0.577 s | 451 | 1,182 / 22 MB |
| 7-Zip (default, -mx5) | 228,484,880 | 87.89 % | 16.139 / 16.139 s | 16 | 2.165 / 2.165 s | 120 | 1,181 / 497 MB |
| 7-Zip -mx9 | 228,269,558 | 87.81 % | 40.724 / 40.724 s | 6 | 3.383 / 3.383 s | 77 | 2,624 / 497 MB |
<!-- end -->

## A large folder whose files have much in common

The folder of a Rust project with all that the compiler had left there: libraries, programs, debug information and caches, many of them twice or three times in different versions.

<!-- numbers: bigfolder -->
**7,349,639,776 bytes in 13,847 files**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 1,386,057,781 | 18.86 % | 4.399 / 5.467 s | 1,671 | 5.132 / 5.471 s | 1,432 | 1,900 / 1,799 MB |
| **Furl -2** (default) | 1,222,875,819 | 16.64 % | 6.773 / 7.142 s | 1,085 | 7.208 / 10.314 s | 1,020 | 2,482 / 3,041 MB |
| Furl -3 | 783,135,635 | 10.66 % | 26.664 / 26.664 s | 276 | 8.697 / 8.697 s | 845 | 4,035 / 3,728 MB |
| tar + zstd (default, -3) | 2,084,233,586 | 28.36 % | 14.503 / 15.966 s | 507 | 19.537 / 30.026 s | 376 | 104 / 17 MB |
| tar + zstd -T0 | 2,084,233,586 | 28.36 % | 16.209 / 18.720 s | 453 | 35.390 / 36.981 s | 208 | 215 / 17 MB |
| tar + zstd -1 | 2,311,207,258 | 31.45 % | 16.636 / 17.125 s | 442 | 21.965 / 24.296 s | 335 | 36 / 15 MB |
| tar + zstd -19 -T0 | 1,610,289,481 | 21.91 % | 273.897 / 273.897 s | 27 | 24.026 / 24.026 s | 306 | 2,236 / 23 MB |
| 7-Zip (default, -mx5) | 1,259,672,885 | 17.14 % | 136.072 / 136.072 s | 54 | 13.777 / 13.777 s | 533 | 8,175 / 5,177 MB |
| 7-Zip -mx9 | 897,151,970 | 12.21 % | 210.303 / 210.303 s | 35 | 17.639 / 17.639 s | 417 | 43,736 / 7,830 MB |
<!-- end -->

zstd can look farther back when told to: `-19 --long=31` makes 948,107,237 bytes of the tar file, in 314 s (measured with version 1.3.0 of Furl).

## Single files

### Silesia, one tar file

<!-- numbers: silesia.tar -->
**211,948,032 bytes**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 57,561,865 | 27.16 % | 0.146 / 0.155 s | 1,452 | 0.085 / 0.098 s | 2,494 | 258 / 276 MB |
| **Furl -2** (default) | 48,474,052 | 22.87 % | 0.271 / 0.285 s | 782 | 0.164 / 0.197 s | 1,292 | 569 / 493 MB |
| Furl -3 | 42,425,623 | 20.02 % | 1.274 / 1.426 s | 166 | 0.302 / 0.343 s | 702 | 1,760 / 887 MB |
| zstd (default, -3) | 66,218,492 | 31.24 % | 0.349 / 0.420 s | 607 | 0.272 / 0.303 s | 779 | 97 / 11 MB |
| zstd -T0 | 66,218,492 | 31.24 % | 0.199 / 0.234 s | 1,065 | 0.236 / 0.297 s | 898 | 237 / 11 MB |
| zstd -1 | 73,292,293 | 34.58 % | 0.169 / 0.204 s | 1,254 | 0.223 / 0.251 s | 950 | 35 / 9 MB |
| zstd -19 -T0 | 52,849,006 | 24.93 % | 32.501 / 32.501 s | 7 | 0.469 / 0.469 s | 452 | 868 / 17 MB |
| 7-Zip (default, -mx5) | 49,610,026 | 23.41 % | 34.666 / 34.666 s | 6 | 1.459 / 1.459 s | 145 | 954 / 271 MB |
| 7-Zip -mx9 | 48,690,074 | 22.97 % | 77.059 / 77.059 s | 3 | 1.702 / 1.702 s | 125 | 2,191 / 269 MB |
<!-- end -->

### The three folders from above as tar files

All programs get the same ones. 7-Zip makes 20,099,252, 23,603,602 and 35,877,977 bytes of them at `-mx9`.

**Python's source code**

<!-- numbers: py.tar -->
**104,684,032 bytes**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 24,701,810 | 23.60 % | 0.071 / 0.075 s | 1,474 | 0.043 / 0.048 s | 2,435 | 145 / 170 MB |
| **Furl -2** (default) | 22,093,117 | 21.10 % | 0.162 / 0.175 s | 646 | 0.094 / 0.100 s | 1,114 | 497 / 278 MB |
| Furl -3 | 17,843,456 | 17.05 % | 1.228 / 1.297 s | 85 | 0.225 / 0.230 s | 465 | 1,170 / 687 MB |
| zstd (default, -3) | 26,524,475 | 25.34 % | 0.129 / 0.143 s | 812 | 0.096 / 0.101 s | 1,090 | 88 / 11 MB |
| zstd -T0 | 26,524,475 | 25.34 % | 0.084 / 0.104 s | 1,246 | 0.094 / 0.105 s | 1,114 | 148 / 11 MB |
| zstd -1 | 28,483,538 | 27.21 % | 0.072 / 0.079 s | 1,454 | 0.088 / 0.095 s | 1,190 | 32 / 9 MB |
<!-- end -->

**Windows programs**

<!-- numbers: x64.tar -->
**72,146,432 bytes**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 20,919,420 | 29.00 % | 0.092 / 0.099 s | 784 | 0.062 / 0.067 s | 1,164 | 248 / 196 MB |
| **Furl -2** (default) | 19,858,343 | 27.53 % | 0.108 / 0.127 s | 668 | 0.076 / 0.081 s | 949 | 278 / 278 MB |
| Furl -3 | 17,492,347 | 24.25 % | 0.631 / 0.672 s | 114 | 0.121 / 0.137 s | 596 | 729 / 316 MB |
| zstd (default, -3) | 31,680,151 | 43.91 % | 0.120 / 0.130 s | 601 | 0.087 / 0.094 s | 829 | 97 / 11 MB |
| zstd -T0 | 31,680,151 | 43.91 % | 0.088 / 0.105 s | 820 | 0.089 / 0.095 s | 811 | 123 / 11 MB |
| zstd -1 | 35,558,194 | 49.29 % | 0.064 / 0.069 s | 1,127 | 0.080 / 0.087 s | 902 | 33 / 9 MB |
<!-- end -->

**Sounds and photographs**

<!-- numbers: media.tar -->
**49,899,520 bytes**

| | size | of original | pack: best / middle | MB/s | unpack: best / middle | MB/s | memory pack / unpack |
|---|---:|---:|---:|---:|---:|---:|---:|
| Furl -1 | 32,907,044 | 65.95 % | 0.068 / 0.075 s | 734 | 0.043 / 0.051 s | 1,160 | 183 / 147 MB |
| **Furl -2** (default) | 32,713,954 | 65.56 % | 0.085 / 0.091 s | 587 | 0.046 / 0.053 s | 1,085 | 155 / 140 MB |
| Furl -3 | 31,834,220 | 63.80 % | 0.396 / 0.420 s | 126 | 0.112 / 0.114 s | 446 | 270 / 138 MB |
| zstd (default, -3) | 41,576,626 | 83.32 % | 0.076 / 0.086 s | 657 | 0.048 / 0.048 s | 1,040 | 100 / 11 MB |
| zstd -T0 | 41,576,626 | 83.32 % | 0.064 / 0.075 s | 780 | 0.045 / 0.049 s | 1,109 | 107 / 11 MB |
| zstd -1 | 42,045,933 | 84.26 % | 0.037 / 0.042 s | 1,349 | 0.042 / 0.045 s | 1,188 | 35 / 9 MB |
<!-- end -->

## Everyday folders

Measured with version 1.1.0. Sizes have changed by less than 0.2 % since, except where such a folder has packed files in it.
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

## Other settings of 7-Zip

Measured with version 1.1.0.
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
python tools/benchlock.py --limit 3000 -- python bench/compare.py -n 9 --zstd path\to\zstd.exe --json docs/benchmarks.json silesia.tar folder...
python bench/chart.py
python tools/benchlock.py --limit 3000 -- python bench/formats.py folder
```

Silesia is the usual [corpus](https://sun.aei.polsl.pl/~sdeor/index.php?page=silesia) as one tar file. The Python source is the
source tree of Python 3.12.4 (4,498 files). The packages are what a developer's PC had in its caches, chosen by a hash of their names. The Windows programs are 7 files: `7z.dll`, `KernelBase.dll`,
`Windows.UI.Xaml.dll`, `d3d11.dll`, `mshtml.dll`, `ntoskrnl.exe`, `shell32.dll`. Media are 70 sounds without compression and 36
photographs in JPEG. Other data gives other results; pictures, sound and video that are compressed already hardly shrink with any
of them.
