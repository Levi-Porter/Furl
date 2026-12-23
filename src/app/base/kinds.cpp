#include "app/base/kinds.hpp"

#include <algorithm>
#include <ranges>

namespace furl::app {
namespace {

struct Known {
    std::wstring_view ext;
    Kind kind;
    std::wstring_view name;
};

constexpr auto kKnown = [] {
    using enum Kind;
    std::array table = {
        // Text
        Known{L"txt", text, L"Text document"},
        Known{L"md", text, L"Markdown"},
        Known{L"pdf", text, L"PDF document"},
        Known{L"doc", text, L"Word document"},
        Known{L"docx", text, L"Word document"},
        Known{L"rtf", text, L"Rich text"},
        Known{L"odt", text, L"OpenDocument text"},
        Known{L"epub", text, L"E-book"},
        Known{L"csv", text, L"CSV table"},
        Known{L"tsv", text, L"TSV table"},
        Known{L"xls", text, L"Excel workbook"},
        Known{L"xlsx", text, L"Excel workbook"},
        Known{L"ods", text, L"OpenDocument sheet"},
        Known{L"ppt", text, L"PowerPoint slides"},
        Known{L"pptx", text, L"PowerPoint slides"},
        Known{L"log", text, L"Log"},
        Known{L"tex", text, L"LaTeX"},
        Known{L"srt", text, L"Subtitles"},
        Known{L"po", text, L"Translation"},
        Known{L"eml", text, L"Mail message"},
        Known{L"url", text, L"Internet shortcut"},
        // Code
        Known{L"c", code, L"C source"},
        Known{L"h", code, L"C header"},
        Known{L"cpp", code, L"C++ source"},
        Known{L"cc", code, L"C++ source"},
        Known{L"cxx", code, L"C++ source"},
        Known{L"hpp", code, L"C++ header"},
        Known{L"hxx", code, L"C++ header"},
        Known{L"inl", code, L"C++ header"},
        Known{L"cs", code, L"C# source"},
        Known{L"rs", code, L"Rust source"},
        Known{L"go", code, L"Go source"},
        Known{L"java", code, L"Java source"},
        Known{L"kt", code, L"Kotlin source"},
        Known{L"swift", code, L"Swift source"},
        Known{L"py", code, L"Python script"},
        Known{L"rb", code, L"Ruby script"},
        Known{L"php", code, L"PHP script"},
        Known{L"lua", code, L"Lua script"},
        Known{L"js", code, L"JavaScript"},
        Known{L"mjs", code, L"JavaScript"},
        Known{L"jsx", code, L"JavaScript"},
        Known{L"ts", code, L"TypeScript"},
        Known{L"tsx", code, L"TypeScript"},
        Known{L"html", code, L"Web page"},
        Known{L"htm", code, L"Web page"},
        Known{L"css", code, L"Style sheet"},
        Known{L"scss", code, L"Style sheet"},
        Known{L"vue", code, L"Vue component"},
        Known{L"json", code, L"JSON"},
        Known{L"xml", code, L"XML"},
        Known{L"xaml", code, L"XAML"},
        Known{L"yaml", code, L"YAML"},
        Known{L"yml", code, L"YAML"},
        Known{L"toml", code, L"TOML"},
        Known{L"ini", code, L"Settings"},
        Known{L"cfg", code, L"Settings"},
        Known{L"conf", code, L"Settings"},
        Known{L"sql", code, L"SQL script"},
        Known{L"sh", code, L"Shell script"},
        Known{L"ps1", code, L"PowerShell script"},
        Known{L"bat", code, L"Batch file"},
        Known{L"cmd", code, L"Batch file"},
        Known{L"cmake", code, L"CMake script"},
        Known{L"glsl", code, L"Shader"},
        Known{L"hlsl", code, L"Shader"},
        Known{L"vert", code, L"Shader"},
        Known{L"frag", code, L"Shader"},
        Known{L"sln", code, L"VS solution"},
        Known{L"vcxproj", code, L"VS project"},
        Known{L"csproj", code, L"VS project"},
        Known{L"ipynb", code, L"Notebook"},
        Known{L"gradle", code, L"Gradle script"},
        Known{L"rc", code, L"Resource script"},
        Known{L"gitignore", code, L"Git settings"},
        Known{L"asm", code, L"Assembly source"},
        // Programs
        Known{L"exe", program, L"Application"},
        Known{L"dll", program, L"Library"},
        Known{L"sys", program, L"Driver"},
        Known{L"msi", program, L"Installer"},
        Known{L"msix", program, L"Installer"},
        Known{L"ocx", program, L"Library"},
        Known{L"lib", program, L"Static library"},
        Known{L"a", program, L"Static library"},
        Known{L"obj", program, L"Object file"},
        Known{L"o", program, L"Object file"},
        Known{L"so", program, L"Library"},
        Known{L"pdb", program, L"Debug symbols"},
        Known{L"wasm", program, L"WebAssembly"},
        Known{L"class", program, L"Java class"},
        Known{L"jar", program, L"Java archive"},
        Known{L"apk", program, L"Android app"},
        Known{L"com", program, L"Application"},
        Known{L"pyd", program, L"Python module"},
        Known{L"pyc", program, L"Python bytecode"},
        Known{L"scr", program, L"Screen saver"},
        // Pictures
        Known{L"png", picture, L"PNG picture"},
        Known{L"jpg", picture, L"JPEG picture"},
        Known{L"jpeg", picture, L"JPEG picture"},
        Known{L"gif", picture, L"GIF picture"},
        Known{L"bmp", picture, L"Bitmap picture"},
        Known{L"webp", picture, L"WebP picture"},
        Known{L"tif", picture, L"TIFF picture"},
        Known{L"tiff", picture, L"TIFF picture"},
        Known{L"ico", picture, L"Icon"},
        Known{L"svg", picture, L"SVG drawing"},
        Known{L"psd", picture, L"Photoshop picture"},
        Known{L"heic", picture, L"HEIC picture"},
        Known{L"avif", picture, L"AVIF picture"},
        Known{L"tga", picture, L"Targa picture"},
        Known{L"dds", picture, L"Texture"},
        Known{L"hdr", picture, L"HDR picture"},
        Known{L"exr", picture, L"HDR picture"},
        Known{L"ai", picture, L"Illustrator drawing"},
        Known{L"xcf", picture, L"GIMP picture"},
        Known{L"kra", picture, L"Krita picture"},
        Known{L"cr2", picture, L"Camera raw picture"},
        Known{L"nef", picture, L"Camera raw picture"},
        Known{L"arw", picture, L"Camera raw picture"},
        Known{L"dng", picture, L"Camera raw picture"},
        // Sound and video
        Known{L"mp3", media, L"MP3 audio"},
        Known{L"wav", media, L"Wave audio"},
        Known{L"flac", media, L"FLAC audio"},
        Known{L"ogg", media, L"Ogg audio"},
        Known{L"opus", media, L"Opus audio"},
        Known{L"m4a", media, L"AAC audio"},
        Known{L"aac", media, L"AAC audio"},
        Known{L"wma", media, L"Windows Media audio"},
        Known{L"aiff", media, L"AIFF audio"},
        Known{L"mid", media, L"MIDI music"},
        Known{L"mp4", media, L"MP4 video"},
        Known{L"m4v", media, L"MP4 video"},
        Known{L"mkv", media, L"Matroska video"},
        Known{L"mov", media, L"QuickTime video"},
        Known{L"avi", media, L"AVI video"},
        Known{L"webm", media, L"WebM video"},
        Known{L"wmv", media, L"Windows Media video"},
        Known{L"mpg", media, L"MPEG video"},
        Known{L"mpeg", media, L"MPEG video"},
        Known{L"flv", media, L"Flash video"},
        // Other, worth a proper name
        Known{L"zip", other, L"ZIP archive"},
        Known{L"7z", other, L"7-Zip archive"},
        Known{L"rar", other, L"RAR archive"},
        Known{L"gz", other, L"GZip archive"},
        Known{L"zst", other, L"Zstandard archive"},
        Known{L"tar", other, L"Tar archive"},
        Known{L"furl", other, L"Furl archive"},
        Known{L"iso", other, L"Disc image"},
        Known{L"bin", other, L"Binary data"},
        Known{L"dat", other, L"Data"},
        Known{L"db", other, L"Database"},
        Known{L"sqlite", other, L"Database"},
        Known{L"ttf", other, L"Font"},
        Known{L"otf", other, L"Font"},
        Known{L"woff", other, L"Web font"},
        Known{L"woff2", other, L"Web font"},
        Known{L"glb", other, L"3D model"},
        Known{L"fbx", other, L"3D model"},
        Known{L"blend", other, L"Blender scene"},
        Known{L"lnk", other, L"Shortcut"},
        Known{L"tmp", other, L"Temporary file"},
        Known{L"bak", other, L"Backup"},
    };
    std::ranges::sort(table, {}, &Known::ext);
    return table;
}();

// Lower-case extension without the dot, empty when there is none or it is too long to be one.
struct Extension {
    std::array<wchar_t, 12> text{};
    std::size_t size = 0;
    [[nodiscard]] std::wstring_view view() const { return {text.data(), size}; }
};

Extension extension_of(std::wstring_view name) {
    Extension out;
    const auto dot = name.find_last_of(L"./\\");
    if (dot == name.npos || name[dot] != L'.' || dot + 1 == name.size()) return out;
    const auto ext = name.substr(dot + 1);
    if (ext.size() > out.text.size()) return out;
    for (const wchar_t c : ext)
        out.text[out.size++] = c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c;
    return out;
}

const Known* look_up(std::wstring_view ext) {
    const auto it = std::ranges::lower_bound(kKnown, ext, {}, &Known::ext);
    return it != kKnown.end() && it->ext == ext ? &*it : nullptr;
}

}  // namespace

Kind kind_of(std::wstring_view file_name) {
    const auto ext = extension_of(file_name);
    const auto* known = ext.size ? look_up(ext.view()) : nullptr;
    return known ? known->kind : Kind::other;
}

std::wstring_view kind_name(Kind kind) {
    static constexpr std::array<std::wstring_view, kKinds> names = {
        L"Text", L"Code", L"Programs", L"Pictures", L"Sound and video", L"Other"};
    return names[static_cast<std::size_t>(kind)];
}

std::wstring type_name(std::wstring_view file_name) {
    const auto ext = extension_of(file_name);
    if (!ext.size) return L"File";
    if (const auto* known = look_up(ext.view())) return std::wstring(known->name);
    std::wstring name(ext.view());
    for (auto& c : name)
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - 32);
    return name + L" file";
}

}  // namespace furl::app
