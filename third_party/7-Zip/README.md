# 7-Zip

`7z.dll` is the unchanged library of 7-Zip 26.06 for x64, by Igor Pavlov. Furl uses it to open archives of other kinds: RAR, 7z,
WIM and more. It is loaded only then, and Furl works without it, but opens fewer kinds.

- 7-Zip is free software under the GNU LGPL, version 2.1 or later. Some of its code is under BSD licenses, and its code for RAR may
  not be used to make a program that creates RAR archives. All of that is in `License.txt`, which has to go along with the library.
- Source code: https://www.7-zip.org
- SHA-256 of `7z.dll`: `500DB9EB17F3C21B729BA41DD02ECFE1823DA05028C7E4BA129084CC74CC364E`

Whoever wants another version puts it in the place of this one, next to `furl.exe` and `FurlApp.exe`.
