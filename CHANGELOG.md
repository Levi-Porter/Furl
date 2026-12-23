# Changes

What is new in each version, for people who use Furl. The app shows these lines when it offers an update.

## 1.1.0

- The standard level (Balanced, `-2`) packs large files about twice as quickly and unpacks them a little sooner. For that their archives get
  larger: by 8 % for mixed data and up to 16 % for programs. Most are still smaller than those of 7-Zip at its strongest setting. Who wants
  them as small as before takes Maximum.
- Folders full of small files, such as source code, are packed more thoroughly: they take up to a third longer than before and get up to 3 %
  smaller, most of them smaller than with 7-Zip.
- Maximum (`-3`) takes a fifth to a half less time, for archives of the same size, and a third less memory for large ones.
- Large archives: less time is lost between their parts.
- Archives made by this version can be opened with 1.0 as well, and the other way round.
- `furl --version` and `furl --help` do what everybody expects.

## 1.0.0

- The first release: the `.furl` format, an app and a command line tool for Windows.
- Opens ZIP, 7z, RAR, TAR, ISO, CAB and many other archives; creates and changes ZIP, 7z and TAR.
- Looks for updates and installs them when you want it.
