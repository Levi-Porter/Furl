"""Environment of the Visual Studio build tools (INCLUDE, LIB, PATH), found once and kept in build/vsenv.json."""
import json, os, subprocess, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def environment():
    cache = os.path.join(ROOT, "build", "vsenv.json")
    if not os.path.exists(cache):
        os.makedirs(os.path.dirname(cache), exist_ok=True)
        installer = r"C:\Program Files (x86)\Microsoft Visual Studio\Installer"
        found = subprocess.run([os.path.join(installer, "vswhere.exe"), "-latest", "-products", "*", "-property", "installationPath"],
                               capture_output=True, text=True).stdout.strip()
        if not found:
            raise SystemExit("Visual Studio or its build tools are needed for headers and libraries.")
        bat = os.path.join(tempfile.mkdtemp(), "env.bat")
        with open(bat, "w") as f:
            f.write(f'@echo off\nset "PATH={installer};%PATH%"\ncall "{found}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul 2>&1\nset\n')
        lines = subprocess.run(["cmd", "/c", bat], capture_output=True, text=True).stdout.splitlines()
        env = dict(l.split("=", 1) for l in lines if "=" in l)
        with open(cache, "w") as f:
            json.dump({k: v for k, v in env.items() if k.upper() in ("INCLUDE", "LIB", "PATH")}, f)
    env = dict(os.environ)
    env.update({k.upper(): v for k, v in json.load(open(cache)).items()})
    return env
