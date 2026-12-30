#pragma once

// DReX native compute provider ABI. Implementations are trusted local Agent
// extensions. No C++ object, exception or ownership crosses this C interface.
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DREX_COMPUTE_PROVIDER_ABI_V1 1u

typedef struct DrexDeviceInfoV1 {
    // Strings are provider-owned and valid until close. UID is globally
    // stable within the vendor + device kind, independent of ordinal.
    const char *kind;
    const char *vendor;
    const char *model;
    const char *uid;
    uint64_t usable_bytes;
    uint32_t hardware_backed; // 0 for reference implementations, 1 for real boards.
    uint32_t device_timer;    // 1: matmul supplies device time, 0: Agent times synchronously.
} DrexDeviceInfoV1;

// Calls are serialized per device, potentially on different host threads.
// Operations must complete before returning, including on error. Return 0
// for success. Failed open/allocate must not transfer ownership.
typedef struct DrexComputeProviderV1 {
    uint32_t abi_version;
    uint32_t struct_bytes;
    int32_t (*open)(const char *kind, uint32_t ordinal, void **context, DrexDeviceInfoV1 *info);
    void (*close)(void *context);
    int32_t (*allocate)(void *context, uint64_t elements, void **buffer);
    void (*release)(void *context, void *buffer);
    int32_t (*upload)(void *context, void *buffer, const float *host, uint64_t elements);
    int32_t (*download)(void *context, float *host, const void *buffer, uint64_t elements);
    // Row-major FP32 multiplication. Write exactly 'rows' output rows,
    // starting at first_row in left and output. Always use all of right.
    int32_t (*matmul)(void *context, const void *left, const void *right, void *output,
                      uint32_t first_row, uint32_t rows, uint32_t inner, uint32_t columns,
                      uint64_t *elapsed_ns);
} DrexComputeProviderV1;

// Return an immutable static table, valid until the library is unloaded.
const DrexComputeProviderV1 *drex_compute_provider_v1(void);

#ifdef __cplusplus
}
#endif
