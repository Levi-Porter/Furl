//! The build script of both programs: gives them icon, version information and manifest.
use std::path::{Path, PathBuf};
use std::{env, fs};

fn main() {
    let of = |name: &str| env::var(name).unwrap();
    let here = PathBuf::from(of("CARGO_MANIFEST_DIR"));
    let root = here.parent().and_then(Path::parent).unwrap();
    let slashes = |p: &Path| p.display().to_string().replace('\\', "/");
    let icon = root.join("assets/furl.ico");
    let manifest = root.join("crates/furl.manifest");
    println!("cargo:rerun-if-changed=../resources.rs");
    println!("cargo:rerun-if-changed={}", icon.display());
    println!("cargo:rerun-if-changed={}", manifest.display());

    let (version, about) = (of("CARGO_PKG_VERSION"), of("CARGO_PKG_DESCRIPTION"));
    let file = if of("CARGO_PKG_NAME") == "furl-cli" { "furl.exe" } else { "FurlApp.exe" };
    let name = file.trim_end_matches(".exe");
    let numbers = version.replace('.', ",") + ",0";
    let icon = slashes(&icon);
    let script = format!(
        r#"#pragma code_page(65001)
LANGUAGE 9, 1
1 ICON "{icon}"
1 VERSIONINFO
FILEVERSION {numbers}
PRODUCTVERSION {numbers}
FILEFLAGSMASK 0x3FL
FILEOS 0x40004L
FILETYPE 0x1L
BEGIN
    BLOCK "StringFileInfo"
    BEGIN
        BLOCK "040904b0"
        BEGIN
            VALUE "CompanyName", "rockenrooster"
            VALUE "FileDescription", "{about}"
            VALUE "FileVersion", "{version}"
            VALUE "InternalName", "{name}"
            VALUE "LegalCopyright", "Copyright (c) 2026 rockenrooster, MIT License"
            VALUE "OriginalFilename", "{file}"
            VALUE "ProductName", "Furl"
            VALUE "ProductVersion", "{version}"
        END
    END
    BLOCK "VarFileInfo"
    BEGIN
        VALUE "Translation", 0x409, 1200
    END
END
"#
    );
    let rc = PathBuf::from(of("OUT_DIR")).join("furl.rc");
    fs::write(&rc, script).unwrap();
    embed_resource::compile(&rc, embed_resource::NONE).manifest_required().unwrap();
    println!("cargo:rustc-link-arg-bins=/MANIFEST:EMBED");
    println!("cargo:rustc-link-arg-bins=/MANIFESTINPUT:{}", manifest.display());
    println!("cargo:rustc-link-arg-bins=/MANIFESTUAC:NO"); // it says so itself
}
