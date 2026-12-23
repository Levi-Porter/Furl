// Tests of the built-in updater against a pretended GitHub: nothing goes to the network, and nothing is
// installed.
//   update_test [--online]     also asks the real GitHub for the newest release and says what it finds
#include <windows.h>
#include <winsock2.h>

#include <bcrypt.h>
#include <wincrypt.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>

#include "app/base/json.hpp"
#include "app/update/installer.hpp"
#include "app/update/key.hpp"
#include "app/update/release.hpp"
#include "app/update/trust.hpp"

namespace {

using namespace furl::app;
namespace fs = std::filesystem;
using Verdict = Release::Verdict;
using Stage = UpdateStatus::Stage;

int g_failures = 0, g_checks = 0;
bool check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) ++g_failures, std::printf("  FAILED: %s\n", what.c_str());
    return ok;
}

// A key as the releases have one, only that this one is made anew each time.
class Signer {
  public:
    Signer() {
        BCRYPT_ALG_HANDLE rsa = nullptr;
        BCryptOpenAlgorithmProvider(&rsa, BCRYPT_RSA_ALGORITHM, nullptr, 0);
        BCryptGenerateKeyPair(rsa, &key_, 2048, 0);
        BCryptFinalizeKeyPair(key_, 0);
        DWORD size = 0;
        CryptExportPublicKeyInfoFromBCryptKeyHandle(key_, X509_ASN_ENCODING, nullptr, 0, nullptr, nullptr,
                                                    &size);
        std::string info(size, '\0'), der, pem;
        auto* const public_key = reinterpret_cast<CERT_PUBLIC_KEY_INFO*>(info.data());
        CryptExportPublicKeyInfoFromBCryptKeyHandle(key_, X509_ASN_ENCODING, nullptr, 0, nullptr, public_key,
                                                    &size);
        CryptEncodeObject(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, public_key, nullptr, &size);
        der.resize(size);
        CryptEncodeObject(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, public_key,
                          reinterpret_cast<BYTE*>(der.data()), &size);
        DWORD length = 0;
        const auto* const bytes = reinterpret_cast<const BYTE*>(der.data());
        CryptBinaryToStringA(bytes, size, CRYPT_STRING_BASE64, nullptr, &length);
        pem.resize(length);
        CryptBinaryToStringA(bytes, size, CRYPT_STRING_BASE64, pem.data(), &length);
        pem.resize(length);
        public_ = "-----BEGIN PUBLIC KEY-----\n" + pem + "-----END PUBLIC KEY-----";
        BCryptCloseAlgorithmProvider(rsa, 0);
    }
    ~Signer() { BCryptDestroyKey(key_); }
    Signer(const Signer&) = delete;
    Signer& operator=(const Signer&) = delete;

    [[nodiscard]] const std::string& public_key() const { return public_; }
    [[nodiscard]] std::string sign(const std::string& data) const {
        Sha256 sha;
        sha.add(data);
        const std::string hex = sha.finish();
        std::string digest;
        for (std::size_t i = 0; i < hex.size(); i += 2)
            digest += static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16));
        BCRYPT_PKCS1_PADDING_INFO padding{BCRYPT_SHA256_ALGORITHM};
        std::string out(256, '\0');
        ULONG size = 0;
        BCryptSignHash(key_, &padding, reinterpret_cast<PUCHAR>(digest.data()),
                       static_cast<ULONG>(digest.size()), reinterpret_cast<PUCHAR>(out.data()),
                       static_cast<ULONG>(out.size()), &size, BCRYPT_PAD_PKCS1);
        out.resize(size);
        return out;
    }

  private:
    BCRYPT_KEY_HANDLE key_ = nullptr;
    std::string public_;
};

std::string sha256_of(std::string_view data) {
    Sha256 sha;
    sha.add(data);
    return sha.finish();
}

const std::string kApi = "https://api.github.com/repos/rockenrooster/Furl/releases/latest";
const std::string kFiles = "https://github.com/rockenrooster/Furl/releases/download/";

struct Server {
    std::map<std::string, std::string> files;
    std::map<std::string, unsigned> status;
    std::wstring network;  // an error that every request gets
    std::string breaks;    // the connection breaks in the middle of this one
    std::atomic<int> requests{0};
    std::atomic<bool> slow{false};
    std::atomic<bool> hangs{false};  // no request gets an answer
};
class PretendWeb final : public Web {
  public:
    explicit PretendWeb(Server& server) : server_(server) {}
    using Web::get;
    Answer get(const std::string& url, const std::function<bool(std::string_view)>& take) override {
        ++server_.requests;
        while (server_.hangs && !stopped_) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (stopped_) return {0, {}, L"The download was stopped."};
        if (!server_.network.empty()) return {0, {}, server_.network};
        if (const auto it = server_.status.find(url); it != server_.status.end()) return {it->second, {}, {}};
        const auto it = server_.files.find(url);
        if (it == server_.files.end()) return {404, {}, {}};
        const std::string_view all = it->second;
        for (std::size_t at = 0; at < all.size(); at += 1000) {
            if (url == server_.breaks && at > all.size() / 2)
                return {0, {}, L"The connection was interrupted."};
            if (!take(all.substr(at, 1000))) return {0, {}, L"The download was stopped."};
            if (server_.slow) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return {200, {}, {}};
    }
    void stop() override { stopped_ = true; }
    void resume() override { stopped_ = false; }

  private:
    Server& server_;
    std::atomic<bool> stopped_{false};
};

// Everything a release consists of, to be spoiled by the tests.
struct Pretend {
    const Signer& signer;
    std::string tag = "v1.1.0", installer = std::string(50'000, 'x') + "installer";
    std::map<std::string, std::string> facts{};  // of the manifest that are different
    bool with_manifest = true, with_signature = true, right_signature = true;
    std::string changelog =
        "# Changes\n\n## 1.2.0\n- Not yet\n\n## 1.1.0 - 2027-01-01\n\n- **Faster** `-2`\n  than before\n- "
        "Second\n\n"
        "## 1.0.1\n- Between\n\n## 1.0.0\n- First\n";

    void publish(Server& s) const {
        const std::string base = kFiles + tag + "/Furl-Setup.exe";
        std::map<std::string, std::string> m{{"schemaVersion", "1"},
                                             {"version", "\"" + tag.substr(1) + "\""},
                                             {"tag", "\"" + tag + "\""},
                                             {"assetName", "\"Furl-Setup.exe\""},
                                             {"downloadUrl", "\"" + base + "\""},
                                             {"sha256", "\"" + sha256_of(installer) + "\""},
                                             {"sizeBytes", std::to_string(installer.size())},
                                             {"createdUtc", "\"2027-01-01T00:00:00.0000000Z\""}};
        for (const auto& [key, value] : facts) m[key] = value;
        std::string manifest = "{";
        for (const auto& [key, value] : m)
            manifest += (manifest.size() > 1 ? ",\"" : "\"") + key + "\":" + value;
        manifest += "}";
        const auto asset = [&](const std::string& url, std::size_t size) {
            return "{\"name\":\"" + url.substr(url.rfind('/') + 1) + "\",\"browser_download_url\":\"" + url +
                   "\",\"size\":" + std::to_string(size) + "}";
        };
        std::string assets = asset(base, installer.size());
        if (with_manifest) assets += "," + asset(base + ".manifest.json", manifest.size());
        if (with_signature) assets += "," + asset(base + ".manifest.sig", 256);
        s.files[kApi] = "{\"tag_name\":\"" + tag + "\",\"assets\":[" + assets + "]}";
        s.files[base] = installer;
        s.files[base + ".manifest.json"] = manifest;
        s.files[base + ".manifest.sig"] = signer.sign(right_signature ? manifest : manifest + " ");
        s.files["https://raw.githubusercontent.com/rockenrooster/Furl/" + tag + "/CHANGELOG.md"] = changelog;
    }
};

const Version kNow{{1, 0, 0, 0}};

Release ask(const Pretend& p, const std::function<void(Server&)>& change = {}) {
    Server s;
    p.publish(s);
    if (change) change(s);
    PretendWeb web(s);
    return newest_release(web, kNow, p.signer.public_key());
}

void test_versions() {
    const auto is = [](std::string_view text, std::array<std::uint32_t, 4> parts) {
        const auto v = Version::parse(text);
        check(v && v->parts == parts, "version " + std::string(text));
    };
    is("1.2", {1, 2, 0, 0});
    is("v1.2.3", {1, 2, 3, 0});
    is(" V10.20.30.40 ", {10, 20, 30, 40});
    for (const char* bad :
         {"", "v", "1", "1.", ".1", "1..2", "1.2.3.4.5", "1.2a", "-1.2", "1.2 3", "1.9999999999", "vv1.2"})
        check(!Version::parse(bad), std::string("no version: \"") + bad + "\"");
    check(*Version::parse("1.0.10") > *Version::parse("1.0.9") &&
              *Version::parse("1.0") == *Version::parse("1.0.0.0"),
          "order of versions");
    check(Version::parse("1.2")->text() == L"1.2.0" && Version::parse("1.2.3.4")->text() == L"1.2.3.4",
          "versions as text");
    check(Version::current() >= kNow, "this version");
}

void test_releases(const Signer& signer) {
    const Release good = ask({signer});
    check(good.verdict == Verdict::good && good.version == Version{{1, 1, 0, 0}} && good.size == 50'009 &&
              good.url == kFiles + "v1.1.0/Furl-Setup.exe",
          "a good release is offered");
    check(good.notes.size() == 2 && good.notes[0].version == Version{{1, 1, 0, 0}} &&
              good.notes[0].items == std::vector<std::wstring>{L"Faster -2 than before", L"Second"} &&
              good.notes[1].items == std::vector<std::wstring>{L"Between"},
          "what is new since this version");
    const auto without_notes = ask({signer}, [](Server& s) {
        std::erase_if(s.files, [](const auto& f) { return f.first.contains("CHANGELOG"); });
    });
    check(without_notes.verdict == Verdict::good && without_notes.notes.empty(), "no notes are no obstacle");

    for (const char* tag : {"v1.0.0", "v0.9.9", "v1.0"})
        check(ask({signer, tag}).verdict == Verdict::nothing_newer, std::string("nothing newer: ") + tag);
    check(ask({signer}, [](Server& s) { s.status[kApi] = 404; }).verdict == Verdict::nothing_newer,
          "no release at all");
    for (const unsigned status : {403u, 429u, 500u, 302u}) {
        const Release r = ask({signer}, [&](Server& s) { s.status[kApi] = status; });
        check(r.verdict == Verdict::unknown && !r.message.empty(), "status " + std::to_string(status));
    }
    check(ask({signer}, [](Server& s) { s.network = L"No network."; }).message == L"No network.",
          "no network");
    for (const char* text : {"", "{", "[]", "{\"tag_name\":7}", "{\"tag_name\":\"next\"}", "null"})
        check(ask({signer}, [&](Server& s) { s.files[kApi] = text; }).verdict == Verdict::unknown,
              std::string("answer ") + text);
    check(ask({signer}, [&](Server& s) { s.files[kApi] = std::string(3 << 20, ' '); }).verdict ==
              Verdict::unknown,
          "an endless answer");

    // Whatever is wrong with it, nothing is offered.
    const auto refused = [&](const Pretend& p, const std::string& what,
                             const std::function<void(Server&)>& change = {}) {
        const Release r = ask(p, change);
        check(r.verdict != Verdict::good && r.url.empty() && !r.message.empty(), what);
    };
    refused({.signer = signer, .with_manifest = false}, "no manifest");
    refused({.signer = signer, .with_signature = false}, "no signature");
    refused({.signer = signer, .right_signature = false}, "a wrong signature");
    const Signer other;
    refused({signer}, "signed by somebody else", [&](Server& s) {
        const std::string base = kFiles + "v1.1.0/Furl-Setup.exe.manifest.";
        s.files[base + "sig"] = other.sign(s.files[base + "json"]);
    });
    refused({signer}, "an empty signature",
            [&](Server& s) { s.files[kFiles + "v1.1.0/Furl-Setup.exe.manifest.sig"].clear(); });
    refused({signer}, "a manifest that was changed",
            [&](Server& s) { s.files[kFiles + "v1.1.0/Furl-Setup.exe.manifest.json"] += " "; });
    refused({signer}, "no manifest behind its address",
            [&](Server& s) { s.status[kFiles + "v1.1.0/Furl-Setup.exe.manifest.json"] = 404; });
    // signed, but not for this release
    const std::map<std::string, std::string> wrong{
        {"schemaVersion", "2"},
        {"version", "\"1.0.9\""},
        {"tag", "\"v1.0.9\""},
        {"assetName", "\"Other-Setup.exe\""},
        {"downloadUrl", "\"https://example.com/Furl-Setup.exe\""},
        {"sha256", "\"\""},
        {"sizeBytes", "1"},
    };
    for (const auto& [key, value] : wrong)
        refused({.signer = signer, .facts = {{key, value}}}, "manifest with another " + key);
    refused({.signer = signer, .facts = {{"sha256", "\"" + std::string(64, 'g') + "\""}}},
            "a checksum of other letters");
    refused({.signer = signer, .facts = {{"sizeBytes", "\"50009\""}}}, "a size that is text");
}

class Folder {
  public:
    Folder()
        : path(fs::temp_directory_path() / ("furl-update-test-" + std::to_string(GetCurrentProcessId()))) {
        fs::create_directories(path);
    }
    ~Folder() {
        std::error_code e;
        fs::remove_all(path, e);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    const fs::path path;
};

void test_downloads(const Signer& signer) {
    const Folder folder;
    const fs::path there = folder.path / "Furl-Setup.exe", partial = folder.path / "Furl-Setup.exe.download";
    const std::string url = kFiles + "v1.1.0/Furl-Setup.exe";
    Server s;
    const Pretend release{signer};
    release.publish(s);
    std::atomic<int> changes{0};
    std::ofstream(there) << "left behind";
    const auto updates = make_updates_with(std::make_unique<PretendWeb>(s), signer.public_key(), kNow,
                                           folder.path, [&] { ++changes; });
    const auto until = [&](Stage stage) {
        for (int i = 0; i < 1000 && updates->status().stage != stage; ++i) Sleep(5);
        return updates->status().stage == stage;
    };
    check(!fs::exists(there), "an old installer is cleaned up");
    updates->download();
    check(updates->status().stage == Stage::unknown && s.requests == 0,
          "nothing is downloaded before anybody has looked");
    check(!updates->install(), "nor installed");
    updates->check();
    updates->check();
    check(until(Stage::available) && updates->status().latest == Version{{1, 1, 0, 0}} &&
              updates->status().notes.size() == 2,
          "a newer version is found");
    check(changes > 1, "the interface hears of it");
    check(s.requests == 4, "only one look at a time");

    s.breaks = url;
    updates->download();
    check(until(Stage::failed) && !fs::exists(there) && !fs::exists(partial),
          "a broken download leaves nothing");
    s.breaks.clear();
    s.files[url][100] = 'y';
    updates->download();
    check(until(Stage::failed) && updates->status().message == L"The download is not what it should be." &&
              !fs::exists(there),
          "another file is noticed");
    s.files[url] = release.installer + "more";
    updates->download();
    check(until(Stage::failed) && updates->status().message == L"The download is not what it should be.",
          "so is a longer one");
    s.files[url] = release.installer;
    s.slow = true;
    updates->download();
    for (int i = 0; i < 1000 && updates->status().progress == 0; ++i) Sleep(1);
    check(updates->status().stage == Stage::downloading, "the download runs");
    updates->cancel();
    check(until(Stage::available) && !fs::exists(partial), "and can be cancelled");
    s.slow = false;
    updates->download();
    check(until(Stage::ready) && fs::file_size(there) == release.installer.size() &&
              updates->status().progress == 1,
          "the installer is there");
    updates->check();
    check(updates->status().stage == Stage::ready, "looking again does not lose it");
    // it is no program, so nothing happens here
    std::wstring why;
    const std::string sum = sha256_of(release.installer);
    check(!start_installer(there, release.installer.size(), sum, why) && why.starts_with(L"Windows"),
          "the right file would be started");
    wchar_t self[4096];
    GetModuleFileNameW(nullptr, self, 4096);
    const HANDLE in_use = CreateFileW((fs::path(self).parent_path() / "furl.exe").c_str(), GENERIC_READ, 0,
                                      nullptr, OPEN_EXISTING, 0, nullptr);
    if (in_use != INVALID_HANDLE_VALUE) {
        check(!start_installer(there, release.installer.size(), sum, why) &&
                  why.starts_with(L"The furl command"),
              "but not while the command line tool is working");
        CloseHandle(in_use);
    }
    // somebody exchanges it on the disk
    std::ofstream(there, std::ios::binary) << std::string(release.installer.size(), 'z');
    check(!updates->install() && updates->status().stage == Stage::failed,
          "an exchanged installer is not started");
    fs::remove(there);
    check(!start_installer(there, 1, {}, why) && !why.empty(), "nor one that is gone");

    // the end comes in the middle of a download
    s.slow = true;
    auto last =
        make_updates_with(std::make_unique<PretendWeb>(s), signer.public_key(), kNow, folder.path, [] {});
    last->check();
    for (int i = 0; i < 1000 && last->status().stage != Stage::available; ++i) Sleep(5);
    last->download();
    last.reset();
    check(!fs::exists(partial), "closing the program stops the download");
    s.slow = false;

    // a server that says nothing
    const auto seconds_of = [](const auto& f) {
        const auto start = std::chrono::steady_clock::now();
        f();
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    };
    last = make_updates_with(std::make_unique<PretendWeb>(s), signer.public_key(), kNow, folder.path, [] {});
    last->check();
    for (int i = 0; i < 1000 && last->status().stage != Stage::available; ++i) Sleep(5);
    s.hangs = true;
    last->download();
    Sleep(20);
    last->cancel();
    for (int i = 0; i < 1000 && last->status().stage != Stage::available; ++i) Sleep(5);
    check(last->status().stage == Stage::available, "a download that hangs can be cancelled");
    last->check();
    Sleep(20);
    check(seconds_of([&] { last.reset(); }) < 5, "closing the program does not wait for the server");
    s.hangs = false;
    check(!is_installed_copy(), "this program was not installed");
}

// The real way into the web, as far as it can be tried without going there.
void test_web() {
    const auto web = make_web(L"Furl/test");
    const auto nothing = [](std::string_view) { return true; };
    for (const char* bad :
         {"", "nonsense", "http://127.0.0.1/", "file:///C:/Windows/win.ini", "ftp://127.0.0.1/"}) {
        const Answer a = web->get(bad, nothing);
        check(a.status == 0 && !a.error.empty(), std::string("no address for updates: ") + bad);
    }
    // a server that takes the call and never says a word
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data)) return;
    const SOCKET server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof at;
    if (bind(server, reinterpret_cast<sockaddr*>(&at), size) == 0 && listen(server, 5) == 0 &&
        getsockname(server, reinterpret_cast<sockaddr*>(&at), &size) == 0) {
        const std::string url = "https://127.0.0.1:" + std::to_string(ntohs(at.sin_port)) + "/x";
        const auto start = std::chrono::steady_clock::now();
        std::atomic<bool> back{false};
        Answer a;
        std::thread caller([&] { a = web->get(url, nothing), back = true; });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(!back, "the server keeps us waiting");
        web->stop();
        caller.join();
        const std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
        check(took.count() < 3 && a.error == L"The download was stopped.",
              "a request that waits can be ended");
        check(web->get(url, nothing).error == L"The download was stopped.", "and none is begun after that");
    }
    closesocket(server);
    WSACleanup();
}

void test_key() {
    check(kReleaseKey.starts_with("-----BEGIN PUBLIC KEY-----") &&
              !is_signed("data", std::string(384, 'x'), kReleaseKey),
          "the key of the releases can be read, and refuses nonsense");
}

}  // namespace

int main(int argc, char** argv) {
    const Signer signer;
    check(is_signed("data", signer.sign("data"), signer.public_key()) &&
              !is_signed("date", signer.sign("data"), signer.public_key()),
          "signatures");
    check(sha256_of("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256");
    test_versions();
    test_releases(signer);
    test_downloads(signer);
    test_web();
    test_key();
    if (argc > 1 && std::string_view(argv[1]) == "--online") {
        const auto web = make_web(L"Furl/test");
        const Release r = newest_release(*web, Version{{0, 1, 0, 0}}, kReleaseKey);
        std::printf("GitHub: verdict %d, version %ls, %llu bytes, %zu versions with notes, \"%ls\"\n",
                    static_cast<int>(r.verdict), r.version.text().c_str(),
                    static_cast<unsigned long long>(r.size), r.notes.size(), r.message.c_str());
    }
    if (g_failures)
        std::printf("%d of %d checks FAILED\n", g_failures, g_checks);
    else
        std::printf("all %d checks passed\n", g_checks);
    return g_failures != 0;
}
