#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace drex::control_limits {

inline constexpr std::size_t kMaximumStableIdentifierBytes = 255;
inline constexpr std::size_t kMaximumEndpointBytes = 1'024;
inline constexpr std::size_t kMaximumDiagnosticBytes = 16'384;

inline constexpr std::size_t kMaximumArguments = 256;
inline constexpr std::size_t kMaximumEnvironmentEntries = 256;
inline constexpr std::size_t kMaximumArgumentBytes = 4'096;
inline constexpr std::size_t kMaximumEnvironmentKeyBytes = 255;
inline constexpr std::size_t kMaximumEnvironmentValueBytes = 8'192;
inline constexpr std::size_t kMaximumProcessBytes = 65'536;

inline constexpr std::size_t kMaximumCpuCoreIds = 65'536;
inline constexpr std::size_t kMaximumComputeResourcesPerNode = 4'096;
inline constexpr std::size_t kMaximumNetworkChannelsPerNode = 4'096;
inline constexpr std::size_t kMaximumComputeRequirementsPerTask = 64;
inline constexpr std::size_t kMaximumLabelsPerResource = 64;
inline constexpr std::size_t kMaximumLabelKeyBytes = 255;
inline constexpr std::size_t kMaximumLabelValueBytes = 1'024;
inline constexpr std::size_t kMaximumVendorBytes = 255;
inline constexpr std::size_t kMaximumModelBytes = 1'024;
inline constexpr std::size_t kMaximumNodeDescriptorBytes = 1'048'576;
inline constexpr std::size_t kMaximumTaskResourceBytes = 262'144;
inline constexpr std::size_t kMaximumNodeDescriptorWireBytes = 4'194'304;
inline constexpr std::size_t kMaximumProcessWireBytes = 98'304;
inline constexpr std::size_t kMaximumTaskResourceWireBytes = 524'288;
inline constexpr std::uint32_t kDefaultListPageSize = 32;
inline constexpr std::uint32_t kMaximumListPageSize = 64;
inline constexpr std::size_t kMaximumListResponseBytes = 8'388'608;

constexpr bool IsStableIdentifier(std::string_view value) {
    return !value.empty() &&
           value.size() <= kMaximumStableIdentifierBytes;
}

constexpr bool IsOptionalStableIdentifier(std::string_view value) {
    return value.size() <= kMaximumStableIdentifierBytes;
}

constexpr bool IsEndpoint(std::string_view value) {
    return !value.empty() && value.size() <= kMaximumEndpointBytes;
}

constexpr bool IsDiagnostic(std::string_view value) {
    return value.size() <= kMaximumDiagnosticBytes;
}

constexpr bool IsLabelKey(std::string_view value) {
    return !value.empty() && value.size() <= kMaximumLabelKeyBytes;
}

constexpr bool IsLabelValue(std::string_view value) {
    return value.size() <= kMaximumLabelValueBytes;
}

inline std::string BoundUtf8Bytes(
    std::string_view value, std::size_t maximum_bytes,
    std::string_view marker = "... [truncated]") {
    if (value.size() <= maximum_bytes) {
        return std::string(value);
    }
    if (marker.size() >= maximum_bytes) {
        std::size_t prefix = maximum_bytes;
        while (prefix > 0 && prefix < marker.size() &&
               (static_cast<unsigned char>(marker[prefix]) & 0xC0U) ==
                   0x80U) {
            --prefix;
        }
        return std::string(marker.substr(0, prefix));
    }
    std::size_t prefix = maximum_bytes - marker.size();
    while (prefix > 0 &&
           (static_cast<unsigned char>(value[prefix]) & 0xC0U) == 0x80U) {
        --prefix;
    }
    std::string bounded(value.substr(0, prefix));
    bounded.append(marker);
    return bounded;
}

inline std::string BoundDiagnostic(std::string_view value) {
    return BoundUtf8Bytes(value, kMaximumDiagnosticBytes);
}

} // namespace drex::control_limits
