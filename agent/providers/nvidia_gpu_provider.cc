#include "agent/providers/nvidia_gpu_provider.h"

#ifndef DREX_HAS_NVML
#define DREX_HAS_NVML 0
#endif

#ifndef DREX_HAS_CUDA_DRIVER
#define DREX_HAS_CUDA_DRIVER 0
#endif

#if DREX_HAS_NVML
#include <nvml.h>
#endif

#if DREX_HAS_CUDA_DRIVER
#include <cuda.h>
#endif

#include <array>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace drex::agent {
namespace {

bool IsValidTier(resource::ComputeTier tier) {
    switch (tier) {
    case resource::ComputeTier::kLow:
    case resource::ComputeTier::kMedium:
    case resource::ComputeTier::kHigh:
        return true;
    }
    return false;
}

class UnavailableNvidiaDeviceSource final : public NvidiaDeviceSource {
  public:
    [[nodiscard]] NvidiaDeviceQueryResult Query() const override {
        return NvidiaDeviceQueryResult::Failure("NVML support was not available when DReX was built");
    }
};

#if DREX_HAS_NVML

std::string NvmlFailure(const std::string &operation, nvmlReturn_t result) {
    const char *description = nvmlErrorString(result);
    return operation + " failed: " + (description == nullptr ? std::string("unknown NVML error") : description);
}

class NvmlSession {
  public:
    NvmlSession() : result_(nvmlInit_v2()) {}
    ~NvmlSession() {
        if (result_ == NVML_SUCCESS) {
            (void)nvmlShutdown();
        }
    }

    NvmlSession(const NvmlSession &) = delete;
    NvmlSession &operator=(const NvmlSession &) = delete;

    [[nodiscard]] nvmlReturn_t result() const { return result_; }

  private:
    nvmlReturn_t result_;
};

std::uint32_t QueryMultiprocessorCount(const std::string &pci_bus_id) {
#if DREX_HAS_CUDA_DRIVER
    if (pci_bus_id.empty() || cuInit(0) != CUDA_SUCCESS) {
        return 0;
    }
    CUdevice device = 0;
    if (cuDeviceGetByPCIBusId(&device, pci_bus_id.c_str()) != CUDA_SUCCESS) {
        return 0;
    }
    int multiprocessor_count = 0;
    if (cuDeviceGetAttribute(&multiprocessor_count, CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, device) != CUDA_SUCCESS ||
        multiprocessor_count <= 0) {
        return 0;
    }
    return static_cast<std::uint32_t>(multiprocessor_count);
#else
    (void)pci_bus_id;
    return 0;
#endif
}

class NvmlDeviceSource final : public NvidiaDeviceSource {
  public:
    [[nodiscard]] NvidiaDeviceQueryResult Query() const override {
        NvmlSession session;
        if (session.result() != NVML_SUCCESS) {
            return NvidiaDeviceQueryResult::Failure(NvmlFailure("nvmlInit_v2", session.result()));
        }

        unsigned int device_count = 0;
        nvmlReturn_t result = nvmlDeviceGetCount_v2(&device_count);
        if (result != NVML_SUCCESS) {
            return NvidiaDeviceQueryResult::Failure(NvmlFailure("nvmlDeviceGetCount_v2", result));
        }

        std::vector<NvidiaDeviceInfo> devices;
        devices.reserve(device_count);
        for (unsigned int index = 0; index < device_count; ++index) {
            nvmlDevice_t device = nullptr;
            result = nvmlDeviceGetHandleByIndex_v2(index, &device);
            if (result != NVML_SUCCESS) {
                return NvidiaDeviceQueryResult::Failure(NvmlFailure("nvmlDeviceGetHandleByIndex_v2", result));
            }

            std::array<char, NVML_DEVICE_UUID_BUFFER_SIZE> uuid{};
            result = nvmlDeviceGetUUID(device, uuid.data(), static_cast<unsigned int>(uuid.size()));
            if (result != NVML_SUCCESS) {
                return NvidiaDeviceQueryResult::Failure(NvmlFailure("nvmlDeviceGetUUID", result));
            }

            std::array<char, NVML_DEVICE_NAME_BUFFER_SIZE> name{};
            result = nvmlDeviceGetName(device, name.data(), static_cast<unsigned int>(name.size()));
            if (result != NVML_SUCCESS) {
                return NvidiaDeviceQueryResult::Failure(NvmlFailure("nvmlDeviceGetName", result));
            }

            nvmlMemory_t memory{};
            result = nvmlDeviceGetMemoryInfo(device, &memory);
            if (result != NVML_SUCCESS) {
                return NvidiaDeviceQueryResult::Failure(NvmlFailure("nvmlDeviceGetMemoryInfo", result));
            }

            NvidiaDeviceInfo info;
            info.uuid = uuid.data();
            info.name = name.data();
            info.memory_bytes = memory.total;

            nvmlPciInfo_t pci{};
            if (nvmlDeviceGetPciInfo_v3(device, &pci) == NVML_SUCCESS) {
                info.pci_bus_id = pci.busId;
            }
            (void)nvmlDeviceGetCudaComputeCapability(device, &info.compute_capability_major,
                                                     &info.compute_capability_minor);
            info.compute_units = QueryMultiprocessorCount(info.pci_bus_id);
            devices.push_back(std::move(info));
        }
        return NvidiaDeviceQueryResult::Success(std::move(devices));
    }
};

#endif

} // namespace

bool NvidiaDeviceQueryResult::ok() const { return error.empty(); }

NvidiaDeviceQueryResult NvidiaDeviceQueryResult::Success(std::vector<NvidiaDeviceInfo> devices) {
    NvidiaDeviceQueryResult result;
    result.devices = std::move(devices);
    return result;
}

NvidiaDeviceQueryResult NvidiaDeviceQueryResult::Failure(std::string error) {
    NvidiaDeviceQueryResult result;
    result.error = std::move(error);
    return result;
}

std::shared_ptr<const NvidiaDeviceSource> CreateNvidiaDeviceSource() {
#if DREX_HAS_NVML
    return std::make_shared<NvmlDeviceSource>();
#else
    return std::make_shared<UnavailableNvidiaDeviceSource>();
#endif
}

NvidiaGpuProvider::NvidiaGpuProvider(NvidiaGpuProviderOptions options)
    : NvidiaGpuProvider(CreateNvidiaDeviceSource(), std::move(options)) {}

NvidiaGpuProvider::NvidiaGpuProvider(std::shared_ptr<const NvidiaDeviceSource> source, NvidiaGpuProviderOptions options)
    : source_(std::move(source)), options_(std::move(options)) {}

std::string_view NvidiaGpuProvider::Name() const { return "nvidia-gpu"; }

ProviderResult NvidiaGpuProvider::Discover() const {
    if (source_ == nullptr) {
        return ProviderResult::Failure("NVIDIA device source must not be null");
    }
    if (options_.profile.empty()) {
        return ProviderResult::Failure("GPU profile must not be empty");
    }
    if (!IsValidTier(options_.tier)) {
        return ProviderResult::Failure("GPU tier is invalid");
    }

    NvidiaDeviceQueryResult queried = source_->Query();
    if (!queried.ok()) {
        return ProviderResult::Failure(std::move(queried.error));
    }

    ProviderInventory inventory;
    std::set<std::string> uuids;
    for (const auto &device : queried.devices) {
        if (device.uuid.empty()) {
            return ProviderResult::Failure("NVML returned a GPU without a UUID");
        }
        if (!uuids.insert(device.uuid).second) {
            return ProviderResult::Failure("NVML returned a duplicate GPU UUID: " + device.uuid);
        }
        if (device.name.empty() || device.memory_bytes == 0) {
            return ProviderResult::Failure("NVML returned incomplete inventory for GPU " + device.uuid);
        }

        resource::ComputeResourceDescriptor gpu;
        gpu.resource_id = "gpu:" + device.uuid;
        gpu.kind = resource::ComputeKind::kGpu;
        gpu.vendor = "NVIDIA";
        gpu.model = device.name;
        gpu.profile = options_.profile;
        gpu.tier = options_.tier;
        gpu.capacity.memory_bytes = device.memory_bytes;
        gpu.capacity.compute_units = device.compute_units;
        gpu.capacity.utilization_percent = 100;
        gpu.labels.emplace("hardware_backed", "true");
        gpu.labels.emplace("provider", "nvml");
        gpu.labels.emplace("uuid", device.uuid);
        if (!device.pci_bus_id.empty()) {
            gpu.labels.emplace("pci_bus_id", device.pci_bus_id);
        }
        if (device.compute_capability_major >= 0 && device.compute_capability_minor >= 0) {
            gpu.labels.emplace("compute_capability", std::to_string(device.compute_capability_major) + "." +
                                                         std::to_string(device.compute_capability_minor));
        }
        if (device.compute_units == 0) {
            gpu.labels.emplace("compute_units", "unavailable");
        } else {
            gpu.labels.emplace("compute_units", "streaming_multiprocessors");
        }
        inventory.compute_resources.push_back(std::move(gpu));
    }
    return ProviderResult::Success(std::move(inventory));
}

} // namespace drex::agent
