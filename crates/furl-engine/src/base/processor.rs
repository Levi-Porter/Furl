//! Everything here is compiled for processors with AVX2 and BMI2. On an older one the programs would end at some instruction
//! with nothing but a number for an error, or worse: count zeros wrongly, because LZCNT runs as BSR there. So this looks
//! before any other code of theirs runs, and is written in the instructions that every x86-64 processor has.
use core::arch::naked_asm;

use windows_sys::Win32::Storage::FileSystem::{GetFileType, WriteFile};
use windows_sys::Win32::System::Console::{GetConsoleWindow, GetStdHandle, STD_ERROR_HANDLE};
use windows_sys::Win32::System::Diagnostics::Debug::FatalAppExitW;
use windows_sys::Win32::System::Threading::{ExitProcess, IsProcessorFeaturePresent, PF_AVX2_INSTRUCTIONS_AVAILABLE};

/// Leaf 1, ecx: FMA, MOVBE, AVX, F16C.
const FACTS_1: u32 = 1 << 12 | 1 << 22 | 1 << 28 | 1 << 29;
/// Leaf 7, ebx: BMI1, AVX2, BMI2.
const FACTS_7: u32 = 1 << 3 | 1 << 5 | 1 << 8;
/// Leaf 0x80000001, ecx: LZCNT.
const FACTS_8: u32 = 1 << 5;

const IN_CONSOLE: &str =
    "furl: this program needs a processor with AVX2 and BMI2 (Intel's since 2013, AMD's since 2015)\r\n";
const IN_WINDOW: &str = "Furl needs a processor with AVX2 and BMI2: Intel's since 2013, AMD's since 2015. This one does not \
                         have them.";
static CONSOLE_TEXT: [u8; IN_CONSOLE.len()] = *IN_CONSOLE.as_bytes().first_chunk().unwrap();
static WINDOW_TEXT: [u16; IN_WINDOW.len() + 1] = {
    let mut wide = [0; IN_WINDOW.len() + 1];
    let mut i = 0;
    while i < IN_WINDOW.len() {
        wide[i] = IN_WINDOW.as_bytes()[i] as u16;
        i += 1;
    }
    wide
};

/// For `checks_processor!`. Does not come back if the processor is too old.
#[unsafe(naked)]
pub unsafe extern "system" fn look_at_processor() -> i32 {
    naked_asm!(
        "push rbx",
        "sub rsp, 48", // room for the functions called, their fifth parameter and a number
        "xor eax, eax",
        "xor ecx, ecx",
        "cpuid",
        "cmp eax, 7",
        "jb 2f",
        "mov eax, 1",
        "xor ecx, ecx",
        "cpuid",
        "not ecx",
        "test ecx, {facts_1}",
        "jnz 2f",
        "mov eax, 7",
        "xor ecx, ecx",
        "cpuid",
        "not ebx",
        "test ebx, {facts_7}",
        "jnz 2f",
        "mov eax, 0x80000001",
        "xor ecx, ecx",
        "cpuid",
        "not ecx",
        "test ecx, {facts_8}",
        "jnz 2f",
        // and Windows saves the wide registers, too
        "mov ecx, {avx2}",
        "call {is_present}",
        "test eax, eax",
        "jz 2f",
        "xor eax, eax",
        "add rsp, 48",
        "pop rbx",
        "ret",
        "2:",
        "mov ecx, {errors}",
        "call {std_handle}",
        "mov rbx, rax",
        "call {console}",
        "test rax, rax",
        "jnz 3f",
        "mov rcx, rbx",
        "call {file_type}",
        "test eax, eax",
        "jnz 3f",
        "xor ecx, ecx",
        "lea rdx, [rip + {window_text}]",
        "call {message}",
        "jmp 4f",
        "3:",
        "mov rcx, rbx",
        "lea rdx, [rip + {console_text}]",
        "mov r8d, {console_size}",
        "lea r9, [rsp + 40]",
        "mov qword ptr [rsp + 32], 0",
        "call {write}",
        "4:",
        "mov ecx, 2",
        "call {exit}",
        "int3",
        facts_1 = const FACTS_1,
        facts_7 = const FACTS_7,
        facts_8 = const FACTS_8,
        avx2 = const PF_AVX2_INSTRUCTIONS_AVAILABLE,
        errors = const STD_ERROR_HANDLE,
        console_size = const IN_CONSOLE.len(),
        is_present = sym IsProcessorFeaturePresent,
        std_handle = sym GetStdHandle,
        console = sym GetConsoleWindow,
        file_type = sym GetFileType,
        message = sym FatalAppExitW,
        write = sym WriteFile,
        exit = sym ExitProcess,
        window_text = sym WINDOW_TEXT,
        console_text = sym CONSOLE_TEXT,
    )
}

/// For the programs: the C runtime calls what stands in this section before anything else.
#[macro_export]
macro_rules! checks_processor {
    () => {
        #[used]
        #[unsafe(link_section = ".CRT$XIC")]
        static LOOK_AT_PROCESSOR: unsafe extern "system" fn() -> i32 = $crate::base::processor::look_at_processor;
    };
}

#[cfg(test)]
mod tests {
    #[test]
    fn this_one_is_good_enough() {
        assert_eq!(unsafe { super::look_at_processor() }, 0);
    }
}
