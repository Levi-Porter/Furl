"""Builds the programs and puts what people get into dist: the folder Furl-VERSION, the same as Furl-VERSION.zip, and the
installer Furl-Setup.exe (that needs Inno Setup 6).

    python tools/ship.py

release.ps1 calls this, signs the result and publishes it.
"""
import glob, os, re, shutil, subprocess, sys, zipfile

from vsenv import ROOT as root

with open(os.path.join(root, "include", "furl", "furl.hpp"), encoding="utf-8") as f:
    version = re.search(r'kVersion = L"([\d.]+)"', f.read()).group(1)
if subprocess.run([sys.executable, os.path.join(root, "tools", "mk.py"), "release", "furl", "FurlApp"]).returncode:
    sys.exit(1)
name = f"Furl-{version}"
folder, archive = os.path.join(root, "dist", name), os.path.join(root, "dist", name + ".zip")
shutil.rmtree(folder, ignore_errors=True)
if os.path.exists(archive):
    os.remove(archive)
os.makedirs(folder)
programs = os.path.join(root, "build", "release", "bin")
for source in (os.path.join(programs, "FurlApp.exe"), os.path.join(programs, "furl.exe"), os.path.join(root, "third_party", "7-Zip", "7z.dll")):
    shutil.copy2(source, folder)
shutil.copy2(os.path.join(root, "third_party", "7-Zip", "License.txt"), os.path.join(folder, "7-Zip License.txt"))
shutil.copy2(os.path.join(root, "LICENSE"), os.path.join(folder, "License.txt"))
with open(os.path.join(folder, "Read me.txt"), "w", encoding="utf-8", newline="\r\n") as f:
    f.write(f"""Furl {version}

FurlApp.exe   the app. Drop files on it to furl them, or an archive to unfurl it.
furl.exe      the same for the command line; start it without anything for a list of commands.
7z.dll        opens RAR, 7z and others. Keep it in the same folder as the programs.

Needs Windows 10 or 11 and a processor with AVX2 (Intel since 2013, AMD since 2015). There is nothing to install.
Furl is free software under the MIT License: https://github.com/rockenrooster/Furl

7z.dll is the library of 7-Zip by Igor Pavlov (https://www.7-zip.org, where its source code is, too). 7-Zip is licensed
under the GNU LGPL, some parts under BSD licenses, and its code for RAR may not be used to make a program that creates RAR
archives. See "7-Zip License.txt".
""")
with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for f in sorted(os.listdir(folder)):
        z.write(os.path.join(folder, f), f"{name}/{f}")
setup = os.path.join(root, "dist", "Furl-Setup.exe")
if os.path.exists(setup):
    os.remove(setup)
compilers = [p for base in (os.environ["ProgramFiles(x86)"], os.path.join(os.environ["LOCALAPPDATA"], "Programs"))
             for p in glob.glob(os.path.join(base, "Inno Setup *", "ISCC.exe"))]
if compilers:
    subprocess.run([sorted(compilers)[-1], "/Q", f"/DAppVersion={version}", f"/DSourceDir={folder}", f"/DOutputDir={os.path.dirname(setup)}",
                    os.path.join(root, "installer", "Furl.iss")], check=True)
    print(f"{os.path.getsize(setup):12,}  Furl-Setup.exe")
else:
    print("Inno Setup 6 is not there, so there is no installer.")
print(f"{os.path.getsize(archive):12,}  {name}.zip, with")
for f in sorted(os.listdir(folder)):
    print(f"{os.path.getsize(os.path.join(folder, f)):12,}  {f}")
