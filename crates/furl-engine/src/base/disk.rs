//! Memory that stands for a file raises an exception of the operating system when the disk fails, and Rust knows
//! nothing of those. This is what a C compiler makes of
//!
//! ```c
//! __try { f(x); return 0; }
//! __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR) { return 1; }
//! ```
use core::ffi::c_void;
use core::mem::{ManuallyDrop, MaybeUninit};

core::arch::global_asm!(
    ".text",
    ".def furl_call_with_disk",
    ".scl 2",
    ".type 32",
    ".endef",
    ".globl furl_call_with_disk",
    ".p2align 4",
    "furl_call_with_disk:",
    ".seh_proc furl_call_with_disk",
    ".seh_handler __C_specific_handler, @unwind, @except",
    "push rbp",
    ".seh_pushreg rbp",
    "sub rsp, 32",
    ".seh_stackalloc 32",
    ".seh_endprologue",
    "mov rax, rcx",
    "mov rcx, rdx",
    ".Lfurl_disk_begin:",
    "call rax",
    "nop",
    ".Lfurl_disk_end:",
    "xor eax, eax",
    ".Lfurl_disk_return:",
    "add rsp, 32",
    "pop rbp",
    "ret",
    ".Lfurl_disk_failed:",
    "mov eax, 1",
    "jmp .Lfurl_disk_return",
    ".seh_handlerdata",
    ".long 1",
    ".long .Lfurl_disk_begin@IMGREL",
    ".long .Lfurl_disk_end@IMGREL",
    ".long .Lfurl_disk_filter@IMGREL",
    ".long .Lfurl_disk_failed@IMGREL",
    ".text",
    ".seh_endproc",
    // the filter: EXCEPTION_POINTERS* in rcx, and the code is the first thing in the record
    ".p2align 4",
    ".Lfurl_disk_filter:",
    "mov rax, qword ptr [rcx]",
    "xor ecx, ecx",
    "cmp dword ptr [rax], 0xC0000006",
    "sete cl",
    "mov eax, ecx",
    "ret",
);
unsafe extern "C-unwind" {
    /// 0, or 1 if the disk has failed.
    fn furl_call_with_disk(f: unsafe extern "C-unwind" fn(*mut c_void), x: *mut c_void) -> u32;
}

pub struct DiskFailed;

/// Calls f() and tells when memory in it could not be read or written because the disk failed. What f() was in the
/// middle of is abandoned then, without dropping anything: nothing that others wait for may be in there.
pub fn with_disk<R>(f: impl FnOnce() -> R) -> Result<R, DiskFailed> {
    struct Call<F, R> {
        f: ManuallyDrop<F>,
        result: MaybeUninit<R>,
    }
    unsafe extern "C-unwind" fn call<F: FnOnce() -> R, R>(x: *mut c_void) {
        let x = &mut *x.cast::<Call<F, R>>();
        x.result.write(ManuallyDrop::take(&mut x.f)());
    }
    fn of<F: FnOnce() -> R, R>(_: &Call<F, R>) -> unsafe extern "C-unwind" fn(*mut c_void) {
        call::<F, R>
    }
    let mut x = Call { f: ManuallyDrop::new(f), result: MaybeUninit::uninit() };
    unsafe {
        let run = of(&x);
        match furl_call_with_disk(run, (&raw mut x).cast()) {
            0 => Ok(x.result.assume_init()),
            _ => Err(DiskFailed),
        }
    }
}

#[cfg(test)]
mod tests {
    use windows_sys::Win32::System::Diagnostics::Debug::RaiseException;

    use super::*;

    struct Noted<'a>(&'a mut bool);
    impl Drop for Noted<'_> {
        fn drop(&mut self) {
            *self.0 = true;
        }
    }

    #[test]
    fn a_failing_disk_is_told() {
        assert_eq!(with_disk(|| 7).ok(), Some(7));
        let text = String::from("kept");
        assert_eq!(with_disk(|| text.len()).ok(), Some(4));
        for depth in 0..3 {
            fn fail(depth: u32) -> f64 {
                if depth == 0 {
                    unsafe { RaiseException(0xC000_0006, 0, 0, core::ptr::null()) };
                    return 1.0;
                }
                fail(depth - 1) * 2.0
            }
            let mut dropped = false;
            let kept = (1.5f64, 2.5f64, depth);
            let r = with_disk(|| {
                let _noted = Noted(&mut dropped);
                fail(depth)
            });
            assert!(r.is_err());
            assert_eq!(kept, (1.5, 2.5, depth));
        }
    }

    #[test]
    fn panics_go_through() {
        let r = std::panic::catch_unwind(|| {
            let _ = with_disk(|| std::panic::resume_unwind(Box::new(5)));
        });
        assert_eq!(*r.unwrap_err().downcast::<i32>().unwrap(), 5);
    }
}
