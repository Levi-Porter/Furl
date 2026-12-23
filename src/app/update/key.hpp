// The public half of the key that signs releases. The other one is only in keys\ on the PC that makes them.
// Never change it: copies of Furl that people have installed trust no other.
#pragma once

#include <string_view>

namespace furl::app {

inline constexpr std::string_view kReleaseKey = R"(-----BEGIN PUBLIC KEY-----
MIIBojANBgkqhkiG9w0BAQEFAAOCAY8AMIIBigKCAYEAxmv/jsEbGhvhoPxrT1tm
wxxhFuuOG0YN5htrBDbJgvhXd9i0TIHUZzy+rgA1WYl5yPIgqm1/5VhLBkqfbL8g
yYd3GBS0Org7e1XeNJlSXw32o7ePQYLV2WE/h9LjPXvrSZ0Lr+AT5Uc8Aol28FRF
aL7hC7+G2Lc4w2gxTRy+O2JyOmPPBRkYFZdBdSmlgNLMa4jPm/dA4yUW/X4CglKh
HjIn4ze5K2DgGAOJ2CEq6GLIOJSDLFG3OU+fh6d5oD4BA8qBRxAwdJxBV2KGycXm
2oYnlbhJkaG+kJhvxAAorp05ud8BoUDYQidztJK4+79VWeRpWGGJOeT3YiZEWEam
q2gLQ2t4W9s1wqI837SpM3Aghq2GXWqcMxx0zKDrQ+6LYthvbupvOf3kfb5hSi23
Gh0U5Cx1xo2/j452g1W0s8nh3Lcd1g9vH9jM2wEAQkNnNZvLj6MjLLs9tnSqdK2P
ODqck/HM4nDyWsW2VW34nYfn+uYJccFG/NebkYufJg+VAgMBAAE=
-----END PUBLIC KEY-----)";

}  // namespace furl::app
