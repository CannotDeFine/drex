#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>

namespace drex::compute {

// Copy one provider-owned identity string across the C boundary.
inline std::string ReadDeviceText(const char *value, std::size_t limit) {
    if (value == nullptr || *value == '\0' || strnlen(value, limit + 1) > limit) {
        throw std::runtime_error("missing or too long provider identity");
    }
    std::string result(value);
    if (std::any_of(result.begin(), result.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
        throw std::runtime_error("invalid provider identity");
    }
    return result;
}

} // namespace drex::compute
