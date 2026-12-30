#pragma once

#include "common/resource_model.h"
#include "drex/control/v1/controller.pb.h"

namespace drex::wire {

inline control::v1::ComputeKind ToProto(resource::ComputeKind kind) {
    switch (kind) {
    case resource::ComputeKind::kCpu:
        return control::v1::COMPUTE_KIND_CPU;
    case resource::ComputeKind::kGpu:
        return control::v1::COMPUTE_KIND_GPU;
    case resource::ComputeKind::kNpu:
        return control::v1::COMPUTE_KIND_NPU;
    case resource::ComputeKind::kFpga:
        return control::v1::COMPUTE_KIND_FPGA;
    case resource::ComputeKind::kDpu:
        return control::v1::COMPUTE_KIND_DPU;
    case resource::ComputeKind::kAsic:
        return control::v1::COMPUTE_KIND_ASIC;
    case resource::ComputeKind::kCustom:
        return control::v1::COMPUTE_KIND_CUSTOM;
    }
    return control::v1::COMPUTE_KIND_UNSPECIFIED;
}

inline control::v1::ComputeTier ToProto(resource::ComputeTier tier) {
    switch (tier) {
    case resource::ComputeTier::kLow:
        return control::v1::COMPUTE_TIER_LOW;
    case resource::ComputeTier::kMedium:
        return control::v1::COMPUTE_TIER_MEDIUM;
    case resource::ComputeTier::kHigh:
        return control::v1::COMPUTE_TIER_HIGH;
    }
    return control::v1::COMPUTE_TIER_UNSPECIFIED;
}

inline bool ParseComputeKind(control::v1::ComputeKind input, resource::ComputeKind *output) {
    switch (input) {
    case control::v1::COMPUTE_KIND_CPU:
        *output = resource::ComputeKind::kCpu;
        return true;
    case control::v1::COMPUTE_KIND_GPU:
        *output = resource::ComputeKind::kGpu;
        return true;
    case control::v1::COMPUTE_KIND_NPU:
        *output = resource::ComputeKind::kNpu;
        return true;
    case control::v1::COMPUTE_KIND_FPGA:
        *output = resource::ComputeKind::kFpga;
        return true;
    case control::v1::COMPUTE_KIND_DPU:
        *output = resource::ComputeKind::kDpu;
        return true;
    case control::v1::COMPUTE_KIND_ASIC:
        *output = resource::ComputeKind::kAsic;
        return true;
    case control::v1::COMPUTE_KIND_CUSTOM:
        *output = resource::ComputeKind::kCustom;
        return true;
    case control::v1::COMPUTE_KIND_UNSPECIFIED:
    default:
        return false;
    }
}

inline bool ParseComputeTier(control::v1::ComputeTier input, resource::ComputeTier *output) {
    switch (input) {
    case control::v1::COMPUTE_TIER_LOW:
        *output = resource::ComputeTier::kLow;
        return true;
    case control::v1::COMPUTE_TIER_MEDIUM:
        *output = resource::ComputeTier::kMedium;
        return true;
    case control::v1::COMPUTE_TIER_HIGH:
        *output = resource::ComputeTier::kHigh;
        return true;
    case control::v1::COMPUTE_TIER_UNSPECIFIED:
    default:
        return false;
    }
}

} // namespace drex::wire
