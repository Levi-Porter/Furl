//! The library for archives of other kinds that Windows itself has had since 2018: libarchive, as archiveint.dll. It also
//! serves Explorer and tar.exe. Nothing of it is linked: it is loaded when somebody needs it, always from the system
//! folder.
use core::ffi::{c_char, c_int, c_long, c_ulong, c_void};
use core::ptr::null_mut;
use std::sync::OnceLock;

use windows_sys::Win32::System::LibraryLoader::{GetProcAddress, LOAD_LIBRARY_SEARCH_SYSTEM32, LoadLibraryExW};
use windows_sys::core::w;

use crate::{Errc, Error, Result};

/// libarchive's own types.
#[repr(C)]
pub struct Handle([u8; 0]);
#[repr(C)]
pub struct EntryHandle([u8; 0]);

// Its return values.
pub const END: c_int = 1;
pub const OK: c_int = 0;
pub const RETRY: c_int = -10;
pub const WARN: c_int = -20;
pub const FATAL: c_int = -30;
// Kinds of entries.
pub const KIND_MASK: u32 = 0o170000;
pub const FILE: u32 = 0o100000;
pub const FOLDER: u32 = 0o040000;
pub const LINK: u32 = 0o120000;

pub type ReadCallback = unsafe extern "C" fn(*mut Handle, *mut c_void, *mut *const c_void) -> i64;
pub type SeekCallback = unsafe extern "C" fn(*mut Handle, *mut c_void, i64, c_int) -> i64;
pub type SkipCallback = unsafe extern "C" fn(*mut Handle, *mut c_void, i64) -> i64;
pub type WriteCallback = unsafe extern "C" fn(*mut Handle, *mut c_void, *const c_void, usize) -> i64;
pub type OpenCallback = unsafe extern "C" fn(*mut Handle, *mut c_void) -> c_int;
/// Adds a format or a filter.
pub type Support = unsafe extern "C" fn(*mut Handle) -> c_int;

macro_rules! libarchive {
    (support $($support:ident)* ; $($name:ident($($arg:ty),*) $(-> $result:ty)?;)*) => {
        pub struct Library {
            // Older versions know fewer kinds, which is no reason to do without the others.
            $(pub $support: Option<Support>,)*
            $(pub $name: unsafe extern "C" fn($($arg),*) $(-> $result)?,)*
        }
        impl Library {
            unsafe fn load() -> Option<Self> {
                let module = LoadLibraryExW(w!("archiveint.dll"), null_mut(), LOAD_LIBRARY_SEARCH_SYSTEM32);
                if module.is_null() {
                    return None;
                }
                Some(Self {
                    $($support: core::mem::transmute::<windows_sys::Win32::Foundation::FARPROC, Option<Support>>(
                        GetProcAddress(module, concat!("archive_", stringify!($support), "\0").as_ptr()),
                    ),)*
                    $($name: core::mem::transmute::<
                        unsafe extern "system" fn() -> isize,
                        unsafe extern "C" fn($($arg),*) $(-> $result)?,
                    >(GetProcAddress(module, concat!("archive_", stringify!($name), "\0").as_ptr())?),)*
                })
            }
        }
    };
}
type A = *mut Handle;
type E = *mut EntryHandle;
libarchive! {
    support
    read_support_filter_gzip read_support_filter_bzip2 read_support_filter_compress read_support_filter_lzma
    read_support_filter_xz read_support_filter_lzip read_support_filter_zstd read_support_filter_lz4
    read_support_filter_rpm
    read_support_format_ar read_support_format_cab read_support_format_cpio read_support_format_empty
    read_support_format_iso9660 read_support_format_lha read_support_format_rar read_support_format_rar5
    read_support_format_raw read_support_format_tar read_support_format_warc read_support_format_xar
    read_support_format_zip read_support_format_7zip
    write_add_filter_gzip write_add_filter_bzip2 write_add_filter_xz write_add_filter_zstd;
    read_new() -> A;
    read_free(A) -> c_int;
    read_set_options(A, *const c_char) -> c_int;
    read_set_read_callback(A, ReadCallback) -> c_int;
    read_set_seek_callback(A, SeekCallback) -> c_int;
    read_set_skip_callback(A, SkipCallback) -> c_int;
    read_set_callback_data(A, *mut c_void) -> c_int;
    read_open1(A) -> c_int;
    read_add_passphrase(A, *const c_char) -> c_int;
    read_next_header(A, *mut E) -> c_int;
    read_data_block(A, *mut *const c_void, *mut usize, *mut i64) -> c_int;
    read_header_position(A) -> i64;
    format(A) -> c_int;
    filter_count(A) -> c_int;
    filter_code(A, c_int) -> c_int;
    error_string(A) -> *const c_char;
    entry_pathname(E) -> *const c_char;
    entry_pathname_w(E) -> *const u16;
    entry_hardlink(E) -> *const c_char;
    entry_hardlink_w(E) -> *const u16;
    entry_filetype(E) -> u16;
    entry_size(E) -> i64;
    entry_size_is_set(E) -> c_int;
    entry_mtime(E) -> i64;
    entry_mtime_nsec(E) -> c_long;
    entry_mtime_is_set(E) -> c_int;
    entry_fflags(E, *mut c_ulong, *mut c_ulong);
    entry_is_data_encrypted(E) -> c_int;
    write_new() -> A;
    write_free(A) -> c_int;
    write_set_format_zip(A) -> c_int;
    write_set_format_pax_restricted(A) -> c_int;
    write_set_format_raw(A) -> c_int;
    write_set_options(A, *const c_char) -> c_int;
    write_set_passphrase(A, *const c_char) -> c_int;
    write_set_bytes_per_block(A, c_int) -> c_int;
    write_set_bytes_in_last_block(A, c_int) -> c_int;
    write_open(A, *mut c_void, Option<OpenCallback>, WriteCallback, Option<OpenCallback>) -> c_int;
    write_header(A, E) -> c_int;
    write_data(A, *const c_void, usize) -> i64;
    write_finish_entry(A) -> c_int;
    write_close(A) -> c_int;
    write_fail(A) -> c_int;
    entry_new() -> E;
    entry_free(E);
    entry_copy_pathname_w(E, *const u16);
    entry_set_size(E, i64);
    entry_set_filetype(E, u32);
    entry_set_perm(E, u16);
    entry_set_mtime(E, i64, c_long);
    entry_set_fflags(E, c_ulong, c_ulong);
}

impl Library {
    /// An error if this Windows does not have it, or one that is too old.
    pub fn get() -> Result<&'static Library> {
        // tried once; the library stays loaded
        static LIBRARY: OnceLock<Option<Library>> = OnceLock::new();
        let library = LIBRARY.get_or_init(|| unsafe { Library::load() });
        library.as_ref().ok_or_else(no_support)
    }
}
pub fn no_support() -> Error {
    Error::new(Errc::Unsupported, "This version of Windows has no support for archives of this kind.", "")
}
/// What stands at a pointer that the library has returned, which may be null.
pub unsafe fn text_at<'a>(p: *const c_char) -> Option<&'a [u8]> {
    (!p.is_null()).then(|| core::ffi::CStr::from_ptr(p).to_bytes())
}
pub unsafe fn wide_at(p: *const u16) -> Option<String> {
    if p.is_null() {
        return None;
    }
    let mut n = 0;
    while *p.add(n) != 0 {
        n += 1;
    }
    Some(String::from_utf16_lossy(core::slice::from_raw_parts(p, n)))
}
/// With a zero at the end.
pub fn c_string(s: &str) -> std::ffi::CString {
    std::ffi::CString::new(s.replace('\0', "")).unwrap()
}
