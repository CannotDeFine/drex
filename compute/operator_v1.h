#pragma once

// DReX operator ABI. An operator is a named, versioned function from one
// opaque input to one opaque output. The framework admits, schedules,
// cancels and accounts for operators without knowing what they compute.
//
// A library serves one Agent device and may either
//   - build an operator from the device primitives below, so the same code
//     runs on every device that offers them, or
//   - implement it directly for a device kind it knows (native = 1).
//
// Libraries are trusted local Agent extensions, like compute providers.
// No C++ object, exception or ownership crosses this C interface.
#include "provider_v1.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DREX_OPERATOR_ABI_V1 1u

// Results of DrexOperatorV1.step. Any other value fails the call.
#define DREX_OPERATOR_DONE 0
#define DREX_OPERATOR_MORE 1

typedef struct DrexBytesV1 {
    const void *data;
    uint64_t size;
} DrexBytesV1;

// Primitives of the Agent's device. Buffers hold FP32 elements and count
// toward the session's device memory. Every call is bounds-checked and
// returns 0 on success. Valid until the operator instance is destroyed,
// only from within create, step and destroy.
typedef struct DrexPrimitivesV1 {
    uint32_t struct_bytes;
    uint32_t max_dimension; // largest rows, inner or columns in one product
    void *device;
    int32_t (*allocate)(void *device, uint64_t elements, void **buffer);
    void (*release)(void *device, void *buffer);
    int32_t (*upload)(void *device, void *buffer, const float *host, uint64_t elements);
    int32_t (*download)(void *device, float *host, const void *buffer, uint64_t elements);
    // Row-major output = left * right over the complete shape.
    int32_t (*matmul)(void *device, const void *left, const void *right, void *output,
                      uint32_t rows, uint32_t inner, uint32_t columns);
} DrexPrimitivesV1;

typedef struct DrexOperatorCallV1 {
    const void *input;
    uint64_t input_bytes;
    void *output;
    uint64_t output_capacity;
    uint64_t output_bytes; // set before returning DREX_OPERATOR_DONE
    uint32_t step;         // completed steps of this call, starting at 0
} DrexOperatorCallV1;

typedef struct DrexOperatorV1 {
    const char *name; // 1..64 of [a-z0-9.-], for example "thermal.hotspot"
    uint32_t version; // the input, output and config contract, from 1
    uint32_t native;  // 1: specific to this device, 0: built from primitives
    // Per call, at most 8 MiB. More than 1 MiB needs a direct data path
    // between the client and the Agent.
    uint64_t max_input_bytes;
    uint64_t max_output_bytes;
    // Validate the configuration and keep whatever later calls reuse.
    // primitives is null on a device without them.
    int32_t (*create)(void *context, const DrexPrimitivesV1 *primitives, const void *config,
                      uint64_t config_bytes, void **instance);
    void (*destroy)(void *instance);
    // Advance one call by a bounded amount of work. The framework can run
    // other sessions, or cancel this one, between steps. A new call always
    // starts at step 0, including after a failed one.
    int32_t (*step)(void *instance, DrexOperatorCallV1 *call);
    // One known answer of typical size. The Agent checks it byte for byte
    // before advertising the operator, and its time ranks the devices.
    DrexBytesV1 sample_config;
    DrexBytesV1 sample_input;
    DrexBytesV1 sample_output;
} DrexOperatorV1;

typedef struct DrexOperatorLibraryV1 {
    uint32_t abi_version;
    uint32_t struct_bytes;
    // kind is the Agent's device target, such as "gpu" or "custom:dsp".
    // With a uid, attach to that existing device. Without one the library
    // is the only driver of the device and must fill info. Return nonzero
    // if this library cannot serve the device.
    int32_t (*open)(const char *kind, uint32_t ordinal, const char *uid, void **context,
                    DrexDeviceInfoV1 *info);
    void (*close)(void *context);
    // Operators by index, or null after the last. Valid until close.
    const DrexOperatorV1 *(*describe)(void *context, uint32_t index);
} DrexOperatorLibraryV1;

// Return an immutable static table, valid until the library is unloaded.
const DrexOperatorLibraryV1 *drex_operator_library_v1(void);

#ifdef __cplusplus
}
#endif
