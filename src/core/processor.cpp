// Everything here is compiled for processors with AVX2 and BMI2. On an older one the programs would end at
// some instruction with nothing but a number for an error, or worse: count zeros wrongly, because LZCNT runs
// as BSR there. So this looks before any other code of theirs runs. It belongs to the two programs, not to
// the engine, and is compiled for any x86-64 processor.
#include <windows.h>

#include <intrin.h>

namespace {

bool is_good_enough() {
    constexpr int kFma = 1 << 12, kMovbe = 1 << 22, kAvx = 1 << 28, kF16c = 1 << 29;  // 1, ecx
    constexpr int kBmi1 = 1 << 3, kAvx2 = 1 << 5, kBmi2 = 1 << 8;                     // 7, ebx
    constexpr int kLzcnt = 1 << 5;                                                    // 0x80000001, ecx
    const auto has = [](int leaf, int which, int bits) {
        int registers[4];
        __cpuidex(registers, leaf, 0);
        return (registers[which] & bits) == bits;
    };
    int most[4];
    __cpuid(most, 0);
    return most[0] >= 7 && has(1, 2, kFma | kMovbe | kAvx | kF16c) && has(7, 1, kBmi1 | kAvx2 | kBmi2) &&
           has(static_cast<int>(0x80000001), 2, kLzcnt) &&
           IsProcessorFeaturePresent(
               PF_AVX2_INSTRUCTIONS_AVAILABLE);  // Windows saves the wide registers, too
}

int __cdecl look_at_processor() {
    if (is_good_enough()) return 0;
    static constexpr wchar_t kWindow[] =
        L"Furl needs a processor with AVX2 and BMI2: Intel's since 2013, AMD's since 2015. This one does not "
        L"have them.";
    static constexpr char kConsole[] =
        "furl: this program needs a processor with AVX2 and BMI2 (Intel's since 2013, AMD's since 2015)\r\n";
    if (const HANDLE errors = GetStdHandle(STD_ERROR_HANDLE); GetConsoleWindow() || GetFileType(errors)) {
        DWORD written;
        WriteFile(errors, kConsole, sizeof(kConsole) - 1, &written, nullptr);
    } else {
        FatalAppExitW(0, kWindow);
    }
    ExitProcess(2);
}

}  // namespace

// The C runtime calls what stands in this section before it constructs any object.
#pragma section(".CRT$XIC", long, read)
extern "C" __declspec(allocate(".CRT$XIC")) int(__cdecl* const furl_look_at_processor)() = look_at_processor;
