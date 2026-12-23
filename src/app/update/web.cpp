#include "app/update/web.hpp"

#include <windows.h>

#include <winhttp.h>

#include <mutex>
#include <utility>
#include <vector>

#include "app/base/json.hpp"

namespace furl::app {
namespace {

struct Handle {
    HINTERNET h = nullptr;
    explicit Handle(HINTERNET handle) : h(handle) {}
    ~Handle() {
        if (h) WinHttpCloseHandle(h);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return h != nullptr; }
};

// A request that another thread can end: closing its handle is the only way out of a call that waits for a
// server.
class Request {
  public:
    // Takes the handle over. False if everything has been stopped already.
    [[nodiscard]] bool begin(HINTERNET handle) {
        const std::scoped_lock lock(mutex_);
        handle_ = handle;
        if (stopped_) close();
        return handle_ != nullptr;
    }
    void end() {
        const std::scoped_lock lock(mutex_);
        close();
    }
    void stop() {
        const std::scoped_lock lock(mutex_);
        stopped_ = true;
        close();
    }
    void resume() {
        const std::scoped_lock lock(mutex_);
        stopped_ = false;
    }
    [[nodiscard]] bool stopped() const {
        const std::scoped_lock lock(mutex_);
        return stopped_;
    }

  private:
    void close() {
        if (handle_) WinHttpCloseHandle(std::exchange(handle_, nullptr));
    }
    mutable std::mutex mutex_;
    HINTERNET handle_ = nullptr;
    bool stopped_ = false;
};

// WinHTTP's own errors have no text in the system's tables.
std::wstring describe_network(DWORD code) {
    switch (code) {
        case ERROR_WINHTTP_TIMEOUT:
            return L"The server did not answer in time.";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        case ERROR_WINHTTP_CANNOT_CONNECT:
            return L"GitHub cannot be reached. Check the internet connection.";
        case ERROR_WINHTTP_CONNECTION_ERROR:
            return L"The connection was interrupted.";
        case ERROR_WINHTTP_SECURE_FAILURE:
            return L"There is no secure connection to the server.";
        default:
            return L"The network does not work (error " + std::to_wstring(code) + L").";
    }
}

class WindowsWeb final : public Web {
  public:
    explicit WindowsWeb(std::wstring name) : name_(std::move(name)) {}

    Answer get(const std::string& url, const std::function<bool(std::string_view)>& take) override {
        const auto broken = [this] {
            const DWORD code = GetLastError();
            return Answer{0, {}, request_.stopped() ? kStopped : describe_network(code)};
        };
        std::wstring address = from_utf8(url);
        URL_COMPONENTS parts{};
        parts.dwStructSize = sizeof parts;
        parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = static_cast<DWORD>(-1);
        if (!WinHttpCrackUrl(address.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS)
            return {0, {}, L"That is no address for updates."};
        const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
        const std::wstring path = std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) +
                                  std::wstring(parts.lpszExtraInfo, parts.dwExtraInfoLength);

        const Handle session(
            WinHttpOpen(name_.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
        if (!session) return broken();
        WinHttpSetTimeouts(session.h, 15'000, 15'000, 30'000, 30'000);
        const Handle connection(WinHttpConnect(session.h, host.c_str(), parts.nPort, 0));
        if (!connection) return broken();
        // redirects are followed, but never from a secure address to one that is not
        HINTERNET const request =
            WinHttpOpenRequest(connection.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                               WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!request_.begin(request)) return broken();
        struct End {
            Request& r;
            ~End() { r.end(); }
        } const end{request_};
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(request, nullptr))
            return broken();
        Answer answer;
        DWORD status = 0, size = sizeof status;
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr,
                                 &status, &size, nullptr))
            return broken();
        answer.status = status;
        if (!answer.good()) return answer;
        std::vector<char> buffer(std::size_t{128} << 10);
        for (DWORD n = 0;;) {
            if (!WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &n))
                return broken();
            if (n == 0) return answer;
            if (!take({buffer.data(), n})) return {0, {}, kStopped};
        }
    }
    void stop() override { request_.stop(); }
    void resume() override { request_.resume(); }

  private:
    static constexpr const wchar_t* kStopped = L"The download was stopped.";
    const std::wstring name_;
    Request request_;
};

}  // namespace

Answer Web::get(const std::string& url, std::size_t most) {
    std::string body;
    bool too_much = false;
    Answer a = get(url, [&](std::string_view data) {
        too_much = data.size() > most - body.size();
        if (!too_much) body += data;
        return !too_much;
    });
    if (too_much) a.error = L"The server sent something unexpected.";
    a.body = std::move(body);
    return a;
}

std::unique_ptr<Web> make_web(std::wstring name) {
    return std::make_unique<WindowsWeb>(std::move(name));
}

}  // namespace furl::app
