// Developer aid: records what every thread does. Compiled in only with FURL_TRACE; writes to the file named
// by the environment variable FURL_TRACE when the program ends.
#pragma once

#ifdef FURL_TRACE
#include <chrono>
#include <cstddef>

namespace furl::trace {
class Span {
  public:
    explicit Span(const char* name) noexcept;
    ~Span();

  private:
    const char* name_;
    const char* outer_;
    std::chrono::steady_clock::time_point start_;
    unsigned long long cycles_;  // that the thread has really been running
};
// Counts memory fetched from the system or from the recycler for the innermost span of the calling thread.
void allocated(std::size_t bytes, bool fresh) noexcept;
}  // namespace furl::trace
#define FURL_SPAN_NAME2(a, b) a##b
#define FURL_SPAN_NAME(a, b) FURL_SPAN_NAME2(a, b)
#define FURL_SPAN(name) const ::furl::trace::Span FURL_SPAN_NAME(span_, __LINE__)(name)
#else
#define FURL_SPAN(name) static_cast<void>(0)
#endif
