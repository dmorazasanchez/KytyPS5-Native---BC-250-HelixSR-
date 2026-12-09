#pragma once
#include <cstdlib>

namespace Common {
// Opt-in production gameplay mode: only diagnostic output/sampling is suppressed.
// Never use this switch to bypass a GPU wait, error check or functional game input.
inline bool QuietPlay() {
    static const bool quiet = [] {
        const char* v = std::getenv("KYTY_QUIET_PLAY");
        return v && v[0] == '1';
    }();
    return quiet;
}
} // namespace Common
