#pragma once

#include <openssl/sha.h>

#include <array>
#include <string>

namespace drex::compute {

inline std::string Digest(const std::string &capability) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char *>(capability.data()), capability.size(), digest.data());
    return {reinterpret_cast<const char *>(digest.data()), digest.size()};
}

} // namespace drex::compute
