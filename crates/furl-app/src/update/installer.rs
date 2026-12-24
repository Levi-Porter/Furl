//! The installer (installer\Furl.iss) as seen from the program.
use std::fs::File;
use std::io::Read;
use std::os::windows::fs::OpenOptionsExt;
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command};

use windows::Win32::Foundation::{CloseHandle, HANDLE};
use windows::Win32::Storage::FileSystem::FILE_SHARE_READ;
use windows::Win32::System::Diagnostics::ToolHelp::*;
use windows::Win32::System::Registry::HKEY_LOCAL_MACHINE;
use windows::Win32::System::Threading::*;
use windows::core::{HSTRING, PWSTR};

use super::trust::Sha256;
use crate::shell::platform::{own_path, registry_text};

/// AppId in installer\Furl.iss. Never to be changed: another one would install a second copy beside the first.
const ENTRY: &str =
    "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{E6A8C772-4A80-4EC4-AA5F-BCE8049E0667}_is1";
/// It asks nothing and only shows how far it is, so that the moment between closing and opening is not a blank.
const ARGUMENTS: &str = "/SILENT /SUPPRESSMSGBOXES /NORESTART /CLOSEAPPLICATIONS";

fn own_folder() -> PathBuf {
    own_path().parent().map(PathBuf::from).unwrap_or_default()
}
fn same(a: &Path, b: &Path) -> bool {
    let plain = |p: &Path| p.to_string_lossy().trim_end_matches('\\').to_lowercase();
    plain(a) == plain(b)
}
/// Whether this program is where the installer has put it.
pub fn is_installed_copy() -> bool {
    let place = registry_text(HKEY_LOCAL_MACHINE, &HSTRING::from(ENTRY), "InstallLocation");
    place.is_some_and(|place| same(Path::new(&place), &own_folder()))
}

struct Owned(HANDLE);
impl Drop for Owned {
    fn drop(&mut self) {
        _ = unsafe { CloseHandle(self.0) };
    }
}
fn path_of(process: u32) -> Option<PathBuf> {
    unsafe {
        let process = Owned(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, process).ok()?);
        let (mut path, mut length) = (vec![0u16; 32768], 32768);
        QueryFullProcessImageNameW(process.0, PROCESS_NAME_WIN32, PWSTR(path.as_mut_ptr()), &mut length).ok()?;
        Some(String::from_utf16_lossy(&path[..length as usize]).into())
    }
}
/// The command line tool of this copy is at work.
fn command_is_running() -> bool {
    let command = own_folder().join("furl.exe");
    unsafe {
        let Ok(all) = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0).map(Owned) else { return false };
        let size = size_of::<PROCESSENTRY32W>() as u32;
        let mut entry = PROCESSENTRY32W { dwSize: size, ..Default::default() };
        let mut more = Process32FirstW(all.0, &mut entry).is_ok();
        while more {
            let end = entry.szExeFile.iter().position(|&c| c == 0).unwrap_or(0);
            let name = String::from_utf16_lossy(&entry.szExeFile[..end]);
            if name.eq_ignore_ascii_case("furl.exe") && path_of(entry.th32ProcessID).is_some_and(|p| same(&p, &command))
            {
                return true;
            }
            more = Process32NextW(all.0, &mut entry).is_ok();
        }
    }
    false
}

/// Checks size and SHA-256 once more, while nobody can change the file any more, and starts it. One sentence when that does
/// not work.
pub fn start_installer(file: &Path, size: u64, sha256: &str) -> Result<Child, String> {
    if command_is_running() {
        // the installer would end it in the middle of its work
        return Err("The furl command is still working. Try again when it is done.".into());
    }
    // As long as this is open nobody can write to the file or put another one in its place.
    let opened = File::options().read(true).share_mode(FILE_SHARE_READ.0).open(file);
    let mut held = opened.map_err(|_| "The installer is not there any more. Download it again.")?;
    let (mut sha, mut got, mut buffer) = (Sha256::new(), 0, vec![0; 1 << 20]);
    while let Ok(n @ 1..) = held.read(&mut buffer) {
        sha.add(&buffer[..n]);
        got += n as u64;
    }
    if got != size || sha.finish() != sha256 {
        return Err("The installer is not what it should be. Download it again.".into());
    }
    let started = Command::new(file).raw_arg(ARGUMENTS).spawn();
    drop(held);
    started.map_err(|_| "Windows did not allow the installer to start.".into())
}
