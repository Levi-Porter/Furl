#include "archive/other/seven_zip.hpp"

#include <windows.h>

#include <oleauto.h>
#include <propidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <optional>

#include "archive/container.hpp"
#include "archive/other/reader.hpp"

namespace furl::archive::other {
namespace {

// ---- the interfaces of 7z.dll, which look like COM but need none of it

[[nodiscard]] constexpr GUID interface_id(u8 group, u8 number) noexcept {
    return {0x23170F69, 0x40C1, 0x278A, {0, 0, 0, group, 0, number, 0, 0}};
}
[[nodiscard]] constexpr GUID format_id(u8 number) noexcept {
    return {0x23170F69, 0x40C1, 0x278A, {0x10, 0, 0, 1, 0x10, number, 0, 0}};
}

template <u8 Group, u8 Number, class Base = IUnknown>
struct Interface : Base {
    static constexpr GUID kId = interface_id(Group, Number);
};

struct Progressing : Interface<0, 5> {
    virtual HRESULT __stdcall SetTotal(UINT64 total) noexcept = 0;
    virtual HRESULT __stdcall SetCompleted(const UINT64* done) noexcept = 0;
};
struct SequentialIn : Interface<3, 1> {
    virtual HRESULT __stdcall Read(void* data, UINT32 size, UINT32* done) noexcept = 0;
};
struct SequentialOut : Interface<3, 2> {
    virtual HRESULT __stdcall Write(const void* data, UINT32 size, UINT32* done) noexcept = 0;
};
struct In : Interface<3, 3, SequentialIn> {
    virtual HRESULT __stdcall Seek(INT64 offset, UINT32 origin, UINT64* position) noexcept = 0;
};
struct AskPassword : Interface<5, 0x10> {
    virtual HRESULT __stdcall CryptoGetTextPassword(BSTR* password) noexcept = 0;
};
struct OpenCallback7 : Interface<6, 0x10> {
    virtual HRESULT __stdcall SetTotal(const UINT64* files, const UINT64* bytes) noexcept = 0;
    virtual HRESULT __stdcall SetCompleted(const UINT64* files, const UINT64* bytes) noexcept = 0;
};
struct ExtractCallback : Interface<6, 0x20, Progressing> {
    virtual HRESULT __stdcall GetStream(UINT32 index, SequentialOut** out, INT32 mode) noexcept = 0;
    virtual HRESULT __stdcall PrepareOperation(INT32 mode) noexcept = 0;
    virtual HRESULT __stdcall SetOperationResult(INT32 result) noexcept = 0;
};
struct OtherVolumes : Interface<6, 0x30> {
    virtual HRESULT __stdcall GetProperty(PROPID id, PROPVARIANT* value) noexcept = 0;
    virtual HRESULT __stdcall GetStream(const wchar_t* name, In** in) noexcept = 0;
};
struct InArchive : Interface<6, 0x60> {
    virtual HRESULT __stdcall Open(In* in, const UINT64* most_before, OpenCallback7* callback) noexcept = 0;
    virtual HRESULT __stdcall Close() noexcept = 0;
    virtual HRESULT __stdcall GetNumberOfItems(UINT32* n) noexcept = 0;
    virtual HRESULT __stdcall GetProperty(UINT32 index, PROPID id, PROPVARIANT* value) noexcept = 0;
    virtual HRESULT __stdcall Extract(const UINT32* indices, UINT32 n, INT32 test,
                                      ExtractCallback* callback) noexcept = 0;
    virtual HRESULT __stdcall GetArchiveProperty(PROPID id, PROPVARIANT* value) noexcept = 0;
};
enum : PROPID {
    kPath = 3,
    kName = 4,
    kIsFolder = 6,
    kSize = 7,
    kPacked = 8,
    kAttributes = 9,
    kModified = 12,
    kEncrypted = 15,
    kRemoves = 21,
    kComment = 28,
    kFlaws = 71,
    kUnixMode = 53,
    kLinkTo = 54,
};
enum : INT32 {
    kDone,
    kUnsupported,
    kDataError,
    kBadChecksum,
    kUnavailable,
    kUnexpectedEnd,
    kDataAfterEnd,
    kIsNoArchive,
    kHeaderError,
    kWrongPassword
};

using CreateObject = HRESULT(__stdcall*)(const GUID* format, const GUID* interface_id, void** object);

template <class T>
class Ref {
  public:
    Ref() = default;
    explicit Ref(T* p) noexcept : p_(p) {}  // takes over a reference
    Ref(Ref&& o) noexcept : p_(std::exchange(o.p_, nullptr)) {}
    Ref& operator=(Ref&& o) noexcept {
        std::swap(p_, o.p_);
        return *this;
    }
    ~Ref() {
        if (p_) p_->Release();
    }
    [[nodiscard]] T* get() const noexcept { return p_; }
    T* operator->() const noexcept { return p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }

  private:
    T* p_ = nullptr;
};

// The part of an object that is the same everywhere: counting references and naming what it can do.
template <class... Interfaces>
class Object : public Interfaces... {
  public:
    HRESULT __stdcall QueryInterface(REFIID id, void** out) noexcept override {
        *out = nullptr;
        (void)((id == Interfaces::kId ? (*out = static_cast<Interfaces*>(this), true) : false) || ...);
        if (!*out && id == IID_IUnknown) *out = first(static_cast<Interfaces*>(this)...);
        if (!*out) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG __stdcall AddRef() noexcept override { return ++count_; }
    ULONG __stdcall Release() noexcept override {
        const ULONG n = --count_;
        if (!n) delete this;
        return n;
    }

  protected:
    Object() = default;
    virtual ~Object() = default;

  private:
    template <class First, class... Rest>
    [[nodiscard]] static IUnknown* first(First* p, Rest*...) noexcept {
        return p;
    }
    std::atomic<ULONG> count_{1};
};

struct Value : PROPVARIANT {
    Value() noexcept { PropVariantInit(this); }
    ~Value() {
        if (vt == VT_BSTR) SysFreeString(bstrVal);  // nothing else that is used here owns memory
    }
    Value(const Value&) = delete;
    Value& operator=(const Value&) = delete;
    [[nodiscard]] std::wstring text() const {
        return vt == VT_BSTR && bstrVal ? std::wstring(bstrVal, SysStringLen(bstrVal)) : std::wstring();
    }
    [[nodiscard]] std::optional<u64> number() const noexcept {
        switch (vt) {
            case VT_UI1:
                return bVal;
            case VT_UI2:
                return uiVal;
            case VT_UI4:
                return ulVal;
            case VT_UI8:
                return uhVal.QuadPart;
            case VT_FILETIME:
                return static_cast<u64>(filetime.dwHighDateTime) << 32 | filetime.dwLowDateTime;
            default:
                return {};
        }
    }
    [[nodiscard]] bool yes() const noexcept { return vt == VT_BOOL && boolVal != VARIANT_FALSE; }
};

// What went wrong in our own code while the library was calling it.
struct Trouble {
    std::atomic<u64> position{0};  // of the last read
    std::exception_ptr error;
    const std::stop_token* stop = nullptr;
    template <class F>
    HRESULT guard(F&& f) noexcept {
        try {
            if (stop && stop->stop_requested()) throw Cancelled{};
            return f();
        } catch (...) {
            if (!error) error = std::current_exception();
            return E_ABORT;
        }
    }
    void rethrow() {
        if (error) std::rethrow_exception(std::exchange(error, nullptr));
    }
};

class FileStream final : public Object<In> {
  public:
    FileStream(Volumes file, Trouble& trouble) noexcept : file_(std::move(file)), trouble_(trouble) {}
    HRESULT __stdcall QueryInterface(REFIID id, void** out) noexcept override {
        if (id != SequentialIn::kId) return Object::QueryInterface(id, out);
        AddRef();
        *out = static_cast<SequentialIn*>(this);
        return S_OK;
    }
    HRESULT __stdcall Read(void* data, UINT32 size, UINT32* done) noexcept override {
        if (done) *done = 0;
        return trouble_.guard([&]() -> HRESULT {
            const usize n = file_.read_at(at_, data, size);
            at_ += n;
            trouble_.position = at_;
            if (done) *done = static_cast<UINT32>(n);
            return S_OK;
        });
    }
    HRESULT __stdcall Seek(INT64 offset, UINT32 origin, UINT64* position) noexcept override {
        const i64 from = origin == STREAM_SEEK_SET   ? 0
                         : origin == STREAM_SEEK_CUR ? static_cast<i64>(at_)
                                                     : static_cast<i64>(file_.size());
        if (origin > STREAM_SEEK_END) return STG_E_INVALIDFUNCTION;
        if (offset < -from) return HRESULT_FROM_WIN32(ERROR_NEGATIVE_SEEK);
        at_ = static_cast<u64>(from + offset);
        if (position) *position = at_;
        return S_OK;
    }

  private:
    const Volumes file_;
    u64 at_ = 0;
    Trouble& trouble_;
};

[[nodiscard]] Ref<In> open_stream(const fs::path& path, Trouble& trouble) {
    return Ref<In>(new FileStream(Volumes(path), trouble));
}

[[nodiscard]] HRESULT give_password(const std::wstring& password, bool& asked, BSTR* out) noexcept {
    asked = true;
    *out = nullptr;
    if (password.empty()) return E_ABORT;
    *out = SysAllocStringLen(password.data(), static_cast<UINT>(password.size()));
    return *out ? S_OK : E_OUTOFMEMORY;
}

class Opening final : public Object<OpenCallback7, OtherVolumes, AskPassword> {
  public:
    Opening(const fs::path& path, const std::wstring& password, Trouble& trouble)
        : path_(path), password_(password), trouble_(trouble) {}
    HRESULT __stdcall SetTotal(const UINT64*, const UINT64*) noexcept override { return S_OK; }
    HRESULT __stdcall SetCompleted(const UINT64*, const UINT64*) noexcept override {
        return trouble_.guard([] { return S_OK; });
    }
    HRESULT __stdcall GetProperty(PROPID id, PROPVARIANT* value) noexcept override {
        value->vt = VT_EMPTY;
        return trouble_.guard([&]() -> HRESULT {
            if (id != kName) return S_OK;
            value->bstrVal = SysAllocString(path_.filename().c_str());
            if (!value->bstrVal) return E_OUTOFMEMORY;
            value->vt = VT_BSTR;
            return S_OK;
        });
    }
    // The other volumes lie next to the first one.
    HRESULT __stdcall GetStream(const wchar_t* name, In** in) noexcept override {
        *in = nullptr;
        return trouble_.guard([&]() -> HRESULT {
            const std::wstring_view n = name;
            if (n.empty() || n.find_first_of(L"/\\:") != n.npos) return S_FALSE;
            const fs::path path = path_.parent_path() / n;
            if (!io::File::open(path)) return S_FALSE;  // there is none
            *in = new FileStream(Volumes(path, false), trouble_);
            return S_OK;
        });
    }
    HRESULT __stdcall CryptoGetTextPassword(BSTR* password) noexcept override {
        return give_password(password_, asked, password);
    }

    bool asked = false;

  private:
    const fs::path path_;
    const std::wstring password_;
    Trouble& trouble_;
};

class Extraction final : public Object<ExtractCallback, AskPassword> {
  public:
    Extraction(const std::wstring& password, Receiver& receiver, Trouble& trouble)
        : password_(password), receiver_(receiver), trouble_(trouble) {}

    HRESULT __stdcall SetTotal(UINT64) noexcept override { return S_OK; }
    HRESULT __stdcall SetCompleted(const UINT64*) noexcept override {
        return trouble_.guard([] { return S_OK; });
    }
    HRESULT __stdcall GetStream(UINT32 index, SequentialOut** out, INT32 mode) noexcept override {
        *out = nullptr;
        return trouble_.guard([&]() -> HRESULT {
            current_.reset();
            if (mode > 1) return S_OK;  // passed over on the way to something else
            receiver_.begin(index);
            current_ = index;
            // 1 is said when the result is going to be bad, so that no file comes into being
            if (mode == 0) *out = new Sink(*this, index);
            return S_OK;
        });
    }
    HRESULT __stdcall PrepareOperation(INT32) noexcept override { return S_OK; }
    HRESULT __stdcall SetOperationResult(INT32 result) noexcept override {
        return trouble_.guard([&]() -> HRESULT {
            if (!current_) return S_OK;
            const u32 item = *std::exchange(current_, {});
            if (result == kDone) {
                receiver_.end(item, nullptr);
                return S_OK;
            }
            const Error e =
                result == kUnsupported || result == kUnavailable
                    ? Error{Errc::unsupported, L"This archive uses a method that Furl does not support."}
                : result == kWrongPassword ? Error{Errc::wrong_password}
                                           : Error{Errc::corrupt};
            receiver_.end(item, &e);
            return S_OK;
        });
    }
    HRESULT __stdcall CryptoGetTextPassword(BSTR* password) noexcept override {
        return give_password(password_, asked, password);
    }

    bool asked = false;

  private:
    class Sink final : public Object<SequentialOut> {
      public:
        Sink(Extraction& owner, u32 item) noexcept : owner_(owner), item_(item) {}
        HRESULT __stdcall Write(const void* data, UINT32 size, UINT32* done) noexcept override {
            if (done) *done = 0;
            return owner_.trouble_.guard([&]() -> HRESULT {
                owner_.receiver_.data(item_, at_, {static_cast<const u8*>(data), size});
                at_ += size;
                if (done) *done = size;
                return S_OK;
            });
        }

      private:
        Extraction& owner_;
        const u32 item_;
        u64 at_ = 0;
    };

    const std::wstring password_;
    Receiver& receiver_;
    Trouble& trouble_;
    std::optional<u32> current_;
};

struct Kind {
    u8 number;
    std::wstring_view name;
    bool checksums;          // of the contents
    std::string_view begin;  // of files of this kind; empty: cannot be told from that
    usize at = 0;            // where that stands
};
using namespace std::string_view_literals;
// In the order in which they are tried. What Windows can read as well comes here only when that has failed.
constexpr std::array kKinds{
    Kind{0x07, L"7z", true, "7z\xBC\xAF\x27\x1C"sv},
    Kind{0xCC, L"RAR 5", true, "Rar!\x1A\x07\x01\0"sv},
    Kind{0x03, L"RAR", true, "Rar!\x1A\x07\0"sv},
    Kind{0x01, L"ZIP", true, "PK"sv},
    Kind{0x08, L"CAB", true, "MSCF"sv},
    Kind{0x04, L"ARJ", true, "\x60\xEA"sv},
    Kind{0xE6, L"WIM", true, "MSWIM\0\0\0"sv},
    Kind{0xD2, L"SQUASHFS", false, "hsqs"sv},
    Kind{0xE1, L"XAR", true, "xar!"sv},
    Kind{0xEB, L"RPM", false, "\xED\xAB\xEE\xDB"sv},
    Kind{0x0C, L"XZ", true,
         "\xFD"
         "7zXZ\0"sv},
    Kind{0x0E, L"ZSTD", false, "\x28\xB5\x2F\xFD"sv},
    Kind{0xEF, L"GZIP", true, "\x1F\x8B"sv},
    Kind{0x02, L"BZIP2", true, "BZh"sv},
    Kind{0xEE, L"TAR", false, "ustar"sv, 257},
    Kind{0x06, L"LZH", true, "-lh"sv, 2},
    Kind{0xE7, L"ISO", false, "CD001"sv, 32769},
    Kind{0xE0, L"UDF", false, "BEA01"sv, 32769},
    Kind{0xE5, L"MSI", false, "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1"sv},
    Kind{0xE9, L"CHM", false, "ITSF"sv},
    Kind{0xDC, L"VHD", false, ""sv},  // these two say what they are at their end
    Kind{0xE4, L"DMG", true, ""sv},
};

class OpenedArchive final : public SevenZip::Opened {
  public:
    OpenedArchive(CreateObject create, const fs::path& path, std::wstring_view password,
                  const std::stop_token& stop)
        : password_(password) {
        trouble_.stop = &stop;
        std::array<u8, 32776> head{};
        (void)Volumes(path).read_at(0, head.data(), head.size());
        const std::string_view begin(reinterpret_cast<const char*>(head.data()), head.size());
        const std::wstring extension = io::lower(Volumes::name(path).extension().wstring());
        bool asked = false;
        for (const Kind& kind : kKinds) {
            if (kind.begin.empty() ? extension != L"." + io::lower(std::wstring(kind.name))
                                   : begin.substr(kind.at, kind.begin.size()) != kind.begin)
                continue;
            const GUID format = format_id(kind.number);
            InArchive* a = nullptr;
            if (FAILED(create(&format, &InArchive::kId, reinterpret_cast<void**>(&a))) || !a) continue;
            Ref<InArchive> archive(a);
            Ref<In> in = open_stream(path, trouble_);
            Ref<Opening> opening(new Opening(path, password_, trouble_));
            const UINT64 before = 0;
            const HRESULT r = archive->Open(in.get(), &before, opening.get());
            trouble_.rethrow();
            asked |= opening->asked;
            if (r != S_OK) continue;
            archive_ = std::move(archive);
            in_ = std::move(in);
            opening_ = std::move(opening);
            name_ = kind.name;
            has_checksums_ = kind.checksums;
            break;
        }
        if (!archive_) {
            // names can be encrypted as well: then it is the password that decides whether it is an archive
            if (asked)
                throw Error{password.empty() ? Errc::password_required : Errc::wrong_password, {}, path};
            throw Error{Errc::not_an_archive, {}, path};
        }
        UINT32 count = 0;
        if (archive_->GetNumberOfItems(&count) != S_OK) throw Error{Errc::corrupt, {}, path};
        bool encrypted = false;
        for (UINT32 i = 0; i < count; ++i) {
            SevenZip::Item item;
            item.name = property(i, kPath).text();
            item.folder = property(i, kIsFolder).yes();
            item.encrypted = property(i, kEncrypted).yes();
            if (const auto n = property(i, kSize).number()) item.size = *n, item.size_is_known = true;
            item.packed = property(i, kPacked).number().value_or(0);
            item.modified = property(i, kModified).number().value_or(0);
            const u32 attributes = static_cast<u32>(property(i, kAttributes).number().value_or(0));
            item.attributes = attributes;
            const u32 mode = static_cast<u32>(property(i, kUnixMode).number().value_or(attributes >> 16));
            // some entries only say that a file has to go
            item.link = !property(i, kLinkTo).text().empty() || (mode & 0170000) == 0120000 ||
                        attributes & FILE_ATTRIBUTE_REPARSE_POINT || property(i, kRemoves).yes();
            encrypted |= item.encrypted;
            items_.push_back(std::move(item));
        }
        comment_ = [&] {
            Value v;
            return archive_->GetArchiveProperty(kComment, &v) == S_OK ? v.text() : std::wstring();
        }();
        if (Value v; archive_->GetArchiveProperty(kFlaws, &v) == S_OK) {
            // headers, encrypted ones, no beginning, no end, data, checksum
            constexpr u64 kDamage = 1 << 1 | 1 << 2 | 1 << 3 | 1 << 5 | 1 << 9 | 1 << 10;
            damaged_ = v.number().value_or(0) & kDamage;
        }
        if (encrypted && password.empty()) throw Error{Errc::password_required, {}, path};
        trouble_.stop = nullptr;
    }
    ~OpenedArchive() override {
        if (archive_) archive_->Close();
    }

    [[nodiscard]] const std::vector<SevenZip::Item>& items() const noexcept override { return items_; }
    [[nodiscard]] const std::wstring& format_name() const noexcept override { return name_; }
    [[nodiscard]] const std::wstring& comment() const noexcept override { return comment_; }
    [[nodiscard]] bool has_checksums() const noexcept override { return has_checksums_; }
    [[nodiscard]] bool is_damaged() const noexcept override { return damaged_; }
    [[nodiscard]] u64 position() const noexcept override { return trouble_.position; }

    void extract(std::span<const u32> items, Receiver& receiver, const std::stop_token& stop) override {
        trouble_.stop = &stop;
        const Ref<Extraction> callback(new Extraction(password_, receiver, trouble_));
        static_assert(sizeof(UINT32) == sizeof(u32));
        const HRESULT r = archive_->Extract(reinterpret_cast<const UINT32*>(items.data()),
                                            static_cast<UINT32>(items.size()), 0, callback.get());
        trouble_.stop = nullptr;
        trouble_.rethrow();
        if (r == E_OUTOFMEMORY) throw std::bad_alloc();
        if (r != S_OK) throw Damaged{};
    }

  private:
    [[nodiscard]] Value& property(UINT32 index, PROPID id) {
        value_.emplace();
        if (archive_->GetProperty(index, id, &*value_) != S_OK) value_.emplace();
        return *value_;
    }

    const std::wstring password_;
    Trouble trouble_;
    std::optional<Value> value_;
    Ref<In> in_;
    Ref<Opening> opening_;
    Ref<InArchive> archive_;
    std::vector<SevenZip::Item> items_;
    std::wstring name_, comment_;
    bool has_checksums_ = false, damaged_ = false;
};

// Where it is installed, according to the part of the registry that only administrators can write to.
[[nodiscard]] std::wstring installed_at() {
    for (const wchar_t* const name : {L"Path64", L"Path"}) {
        wchar_t path[MAX_PATH];
        DWORD size = sizeof path;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\7-Zip", name, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
                         nullptr, path, &size) == ERROR_SUCCESS &&
            path[0]) {
            std::wstring p = path;
            if (!p.ends_with(L'\\')) p += L'\\';
            return p;
        }
    }
    return {};
}

// The folder this program is in.
[[nodiscard]] std::wstring own_folder() {
    std::wstring path(512, L'\0');
    for (DWORD n; (n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()))) != 0;) {
        if (n < path.size()) return path.substr(0, path.rfind(L'\\', n) + 1);
        path.resize(path.size() * 4);
    }
    return {};
}

std::atomic<bool> g_hidden{false};

}  // namespace

void SevenZip::hide() noexcept {
    g_hidden = true;
}

const SevenZip* SevenZip::get() {
    if (g_hidden) return nullptr;
    static const std::optional<SevenZip> library = []() -> std::optional<SevenZip> {
        for (const std::wstring& folder : {own_folder(), installed_at()}) {
            if (folder.empty()) continue;
            const HMODULE module =
                LoadLibraryExW((folder + L"7z.dll").c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!module) continue;
            SevenZip s;
            s.create_ = reinterpret_cast<void*>(GetProcAddress(module, "CreateObject"));
            if (s.create_) return s;
        }
        return {};
    }();
    return library ? &*library : nullptr;
}

std::unique_ptr<SevenZip::Opened> SevenZip::open(const fs::path& path, std::wstring_view password,
                                                 const std::stop_token& stop) const {
    return std::make_unique<OpenedArchive>(reinterpret_cast<CreateObject>(create_), path, password, stop);
}

}  // namespace furl::archive::other
