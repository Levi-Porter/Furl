// Gets files from the web, over HTTPS only, with the network code, certificates and proxy settings of
// Windows.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace furl::app {

struct Answer {
    unsigned status = 0;  // of HTTP; 0: there was no answer, see `error`
    std::string body;
    std::wstring error;  // one sentence for people
    [[nodiscard]] bool good() const { return status >= 200 && status < 300; }
};

class Web {
  public:
    virtual ~Web() = default;
    // Follows redirects. A good answer's body goes to `take` piece by piece, until that returns false; the
    // answer then has an error. Answer::body stays empty.
    virtual Answer get(const std::string& url, const std::function<bool(std::string_view)>& take) = 0;
    // The whole body, if it is not larger than `most`.
    [[nodiscard]] Answer get(const std::string& url, std::size_t most);
    // From another thread: ends the request that is under way at once, and every later one, until resume().
    virtual void stop() = 0;
    virtual void resume() = 0;
};

// Tests put something else in its place. `name`: how the program introduces itself.
[[nodiscard]] std::unique_ptr<Web> make_web(std::wstring name);

}  // namespace furl::app
