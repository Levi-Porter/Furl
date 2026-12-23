// Furl public engine API.
//
// Everything here is synchronous and thread-safe per object: call it from a worker thread, pass a
// ProgressFn to follow along and a std::stop_token to cancel. Nothing throws across this boundary.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace furl {

namespace fs = std::filesystem;

inline constexpr std::wstring_view kVersion = L"1.1.1";
inline constexpr std::wstring_view kExtension = L".furl";

// ---------------------------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------------------------

enum class Errc : std::uint32_t {
    ok = 0,
    cancelled,
    not_found,
    access_denied,
    already_exists,
    disk_full,
    io,                   // any other operating system failure, see Error::os_code
    not_an_archive,       // nothing that can be opened
    unsupported_version,  // made by a newer Furl
    corrupt,              // checksum mismatch or malformed data
    password_required,
    wrong_password,
    out_of_memory,
    invalid_argument,
    unsupported,  // an archive of another kind with something in it that only other programs can handle
};

struct Error {
    Errc code = Errc::ok;
    std::wstring detail;        // short English sentence, may be empty
    fs::path path;              // file concerned, may be empty
    std::uint32_t os_code = 0;  // GetLastError() value, 0 when not applicable
};

template <class T = void>
using Result = std::expected<T, Error>;

// One readable sentence for a message box or the console.
[[nodiscard]] std::wstring describe(const Error& error);

// ---------------------------------------------------------------------------------------------
// Kinds of archives
// ---------------------------------------------------------------------------------------------

// Archives of other kinds are opened, extracted, created and changed like Furl's own, with the help of a
// library that is a part of Windows.
enum class Format : std::uint8_t {
    furl,
    zip,
    seven_zip,
    tar,
    tar_gz,
    tar_bz2,
    tar_xz,
    tar_zst,
    other,  // can only be read: RAR, ISO, CAB, LZH ... and single files packed with gzip, xz and so on
};

struct FormatInfo {
    Format format;
    std::wstring_view name;       // L"ZIP"
    std::wstring_view extension;  // of new archives: L".zip"
    std::wstring_view about;      // for people who have to choose, one short sentence
    bool passwords;               // contents can be encrypted ...
    bool hides_names;             // ... and the names as well
    bool comments;                // CreateOptions::comment is kept
};
// What create() can make, Furl's own format first.
[[nodiscard]] std::span<const FormatInfo> creatable_formats() noexcept;
[[nodiscard]] const FormatInfo* find_format(Format format) noexcept;  // null for Format::other

// The format of a new archive with this name. Nothing if the name does not say.
[[nodiscard]] std::optional<Format> format_of(const fs::path& name) noexcept;
// How many characters at the end of a file name tell that it is an archive: 4 for L"a.zip", 7 for
// L"b.tar.gz", 0 if none do.
[[nodiscard]] std::size_t extension_length(std::wstring_view name) noexcept;
// Whether Archive::open() is worth trying, judging by the name.
[[nodiscard]] inline bool is_archive_name(std::wstring_view name) noexcept {
    return extension_length(name) != 0;
}
// Extensions of all archives that can be opened, with their dot and in lower case, Furl's own first.
[[nodiscard]] std::span<const std::wstring_view> archive_extensions() noexcept;

// ---------------------------------------------------------------------------------------------
// Shared option and progress types
// ---------------------------------------------------------------------------------------------

enum class Level : std::uint8_t {
    store = 0,     // no compression, only packaging and checksums
    fast = 1,      // quickest
    balanced = 2,  // default: denser than 7-Zip ultra, quicker than zstd
    maximum = 3,   // smallest
};

enum class Phase : std::uint8_t { scanning, compressing, extracting, testing, finishing };

struct Progress {
    Phase phase = Phase::scanning;
    std::uint64_t bytes_total = 0;   // uncompressed bytes in the whole job, 0 while unknown
    std::uint64_t bytes_done = 0;    // uncompressed bytes finished
    std::uint64_t bytes_packed = 0;  // archive bytes written (create) or read (extract, test)
    std::uint32_t files_total = 0;
    std::uint32_t files_done = 0;
    double seconds = 0;         // since the operation started
    std::wstring_view current;  // archive path of a file being worked on, valid during the call only
};

// Called from engine threads, never concurrently, at most about 60 times a second plus once at the end.
using ProgressFn = std::function<void(const Progress&)>;

// ---------------------------------------------------------------------------------------------
// Creating
// ---------------------------------------------------------------------------------------------

struct Input {
    fs::path source;            // file or folder on disk; folders are added recursively
    std::wstring archive_path;  // name inside the archive; empty = the source's own file name
};

struct CreateOptions {
    std::optional<Format> format;  // empty: what the archive's name says, else Furl's own
    Level level = Level::balanced;
    unsigned threads = 0;               // 0 = all logical processors
    std::wstring password;              // empty = not encrypted; see FormatInfo::passwords
    std::wstring comment;               // free text stored in the archive
    std::vector<std::wstring> exclude;  // wildcard patterns matched against names, e.g. L"*.tmp"
    bool skip_unreadable = true;        // record files that cannot be opened in Stats::skipped
};

struct Skipped {
    fs::path path;
    Error reason;
};

struct Stats {
    std::uint64_t bytes_in = 0;      // uncompressed bytes
    std::uint64_t bytes_packed = 0;  // archive size in bytes
    std::uint32_t files = 0;
    std::uint32_t folders = 0;
    double seconds = 0;
    std::vector<Skipped> skipped;
};

// Writes to a temporary file beside `archive` and renames it on success, so a failed or cancelled run
// never leaves a broken archive or damages an existing one.
[[nodiscard]] Result<Stats> create(const fs::path& archive, std::span<const Input> inputs,
                                   const CreateOptions& options = {}, const ProgressFn& progress = {},
                                   std::stop_token stop = {});

// ---------------------------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------------------------

enum class EntryKind : std::uint8_t { file, folder };

struct Entry {
    std::wstring path;  // relative, '/' separated, never empty, no trailing slash
    EntryKind kind = EntryKind::file;
    std::uint64_t size = 0;        // uncompressed bytes
    std::uint64_t packed = 0;      // this file's estimated share of the archive
    std::uint64_t modified = 0;    // FILETIME (100 ns ticks since 1601, UTC)
    std::uint32_t attributes = 0;  // FILE_ATTRIBUTE_*
    std::uint64_t checksum = 0;    // 64-bit content hash; 0 in archives of other kinds
};

struct MethodShare {
    std::wstring name;  // e.g. L"Text", L"Executable", L"Stored"
    std::uint64_t bytes_in = 0;
    std::uint64_t bytes_packed = 0;
};

struct ArchiveInfo {
    Format format = Format::furl;
    std::wstring format_name = L"Furl";  // L"ZIP", L"RAR 5", L"TAR, XZ" ...
    bool can_change = true;              // whether update() works
    // Whether damage to the contents of files is sure to be noticed. TAR, ISO and some others have nothing to
    // tell by; test() can only say of them that everything could be read.
    bool has_checksums = true;
    // Something is missing or broken apart from the contents of single files. What is listed can still be
    // extracted.
    bool damaged = false;
    std::uint64_t bytes_unpacked = 0;
    std::uint64_t bytes_packed = 0;  // size of the archive file
    std::uint64_t bytes_deduplicated = 0;
    std::uint32_t files = 0;
    std::uint32_t folders = 0;
    std::uint32_t blocks = 0;
    std::uint32_t format_version = 0;  // of Furl's own archives, like the level
    Level level = Level::balanced;
    bool encrypted = false;
    std::uint64_t created = 0;  // FILETIME, UTC
    std::wstring comment;
    std::vector<MethodShare> methods;
};

enum class Conflict : std::uint8_t { replace, skip, rename, abort };

struct ConflictInfo {
    fs::path destination;  // the file that already exists
    std::uint64_t existing_size = 0;
    std::uint64_t existing_modified = 0;
    const Entry* incoming = nullptr;
};

struct ExtractOptions {
    unsigned threads = 0;
    // Asked once per existing file, never concurrently. Empty = replace.
    std::function<Conflict(const ConflictInfo&)> on_conflict;
    std::wstring strip_prefix;  // removed from entry paths, e.g. the folder being browsed
    bool restore_times = true;
    bool restore_attributes = true;
    // Files from an archive that came from the internet are marked the same way, so Windows warns about them
    // too.
    bool keep_web_mark = true;
};

class Archive {
  public:
    // Returns Errc::password_required / wrong_password for encrypted archives.
    [[nodiscard]] static Result<std::unique_ptr<Archive>> open(const fs::path& path,
                                                               std::wstring_view password = {},
                                                               std::stop_token stop = {});
    virtual ~Archive() = default;

    [[nodiscard]] virtual const fs::path& path() const noexcept = 0;
    [[nodiscard]] virtual const ArchiveInfo& info() const noexcept = 0;
    [[nodiscard]] virtual std::span<const Entry> entries() const noexcept = 0;  // sorted by path

    // Extracts the given entry indexes (a folder brings everything below it); empty = everything.
    [[nodiscard]] virtual Result<Stats> extract(std::span<const std::uint32_t> which,
                                                const fs::path& destination,
                                                const ExtractOptions& options = {},
                                                const ProgressFn& progress = {},
                                                std::stop_token stop = {}) = 0;

    // Decodes everything and verifies every checksum without writing files.
    [[nodiscard]] virtual Result<Stats> test(const ProgressFn& progress = {}, std::stop_token stop = {}) = 0;

    // Decodes one file into memory, stopping after `limit` bytes. For previews.
    [[nodiscard]] virtual Result<std::vector<std::byte>> read(std::uint32_t entry,
                                                              std::uint64_t limit = ~0ull) = 0;
};

// Adds, replaces and removes entries. What is not touched is not compressed again, except in 7z and TAR
// archives. `remove` lists archive paths; a folder path removes everything below it. The format stays what it
// is. Same temporary-file guarantee as create().
struct UpdateRequest {
    std::vector<Input> add;
    std::vector<std::wstring> remove;
    std::optional<std::wstring> comment;
};
[[nodiscard]] Result<Stats> update(const fs::path& archive, const UpdateRequest& request,
                                   const CreateOptions& options = {}, const ProgressFn& progress = {},
                                   std::stop_token stop = {});

}  // namespace furl
