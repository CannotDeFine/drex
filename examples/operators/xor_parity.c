/*
 * A complete DReX extension in one file: a new device type and its operator.
 *
 *   cc -shared -fPIC -O2 -I compute -o xor_parity.so examples/operators/xor_parity.c
 *   drex-compute-agent --device=sim-custom:storage-card --node_id=card-1 \
 *       --operators="$PWD/xor_parity.so"
 *   drex call sim-custom:storage-card storage.xor-parity --config=shards.bin < data > parity
 *
 * storage.xor-parity v1
 *   config: one little-endian uint32, the number of shards (2..16)
 *   input:  that many equally long shards, one after the other
 *   output: their bytewise XOR. Any one lost shard is the parity of the rest.
 *
 * This example computes on the CPU and says so: hardware_backed is 0, which
 * DReX only accepts for a sim- device. A driver for a real card would talk
 * to it in create and step, and report its own stable identity.
 */
#include "operator_v1.h"

#include <stdlib.h>
#include <string.h>

enum { MAX_SHARDS = 16,
       STEP_BYTES = 65536 };

struct Parity {
    uint32_t shards;
};

static int32_t create(void *context, const DrexPrimitivesV1 *primitives, const void *config, uint64_t bytes, void **instance) {
    (void)context;
    (void)primitives; /* This device has none. */
    uint32_t shards = 0;
    if (config == NULL || bytes != sizeof(shards)) {
        return -1;
    }
    memcpy(&shards, config, sizeof(shards));
    struct Parity *parity = shards < 2 || shards > MAX_SHARDS ? NULL : malloc(sizeof(*parity));
    if (parity == NULL) {
        return -1;
    }
    parity->shards = shards;
    *instance = parity;
    return 0;
}

static int32_t step(void *instance, DrexOperatorCallV1 *call) {
    const struct Parity *parity = instance;
    const uint64_t shard = call->input_bytes / parity->shards;
    if (shard == 0 || call->input_bytes % parity->shards != 0 || shard > call->output_capacity) {
        return -1;
    }
    /* Return often: other sessions and cancellation wait for this. */
    const uint64_t first = (uint64_t)call->step * STEP_BYTES;
    const uint64_t last = shard - first > STEP_BYTES ? first + STEP_BYTES : shard;
    const unsigned char *in = call->input;
    unsigned char *out = call->output;
    for (uint64_t i = first; i < last; ++i) {
        unsigned char value = 0;
        for (uint32_t k = 0; k < parity->shards; ++k) {
            value ^= in[k * shard + i];
        }
        out[i] = value;
    }
    call->output_bytes = shard;
    return last == shard ? DREX_OPERATOR_DONE : DREX_OPERATOR_MORE;
}

static const unsigned char kSampleConfig[] = {3, 0, 0, 0};
static const unsigned char kSampleOutput[] = {0x07, 0x00};
static const unsigned char kSampleInput[] = {0x01, 0xF0, 0x02, 0x0F, 0x04, 0xFF};

static const DrexOperatorV1 kParity = {
    .name = "storage.xor-parity",
    .version = 1,
    .native = 1,
    .max_input_bytes = 8388608, /* Over 1 MiB needs an Agent with --direct_address. */
    .max_output_bytes = 4194304,
    .create = create,
    .destroy = free,
    .step = step,
    .sample_config = {kSampleConfig, sizeof(kSampleConfig)},
    .sample_input = {kSampleInput, sizeof(kSampleInput)},
    .sample_output = {kSampleOutput, sizeof(kSampleOutput)},
};

static int32_t open_device(const char *kind, uint32_t ordinal, const char *uid, void **context, DrexDeviceInfoV1 *info) {
    if (strcmp(kind, "sim-custom:storage-card") != 0 || ordinal != 0) {
        return -1;
    }
    if (uid == NULL) {
        info->kind = "sim-custom:storage-card";
        info->vendor = "DReX example";
        info->model = "XOR parity on the CPU";
        info->uid = "xor-parity-0";
        info->usable_bytes = 64ULL << 20;
        info->hardware_backed = 0;
    } else if (strcmp(uid, "xor-parity-0") != 0) {
        return -1;
    }
    *context = NULL;
    return 0;
}

static void close_device(void *context) { (void)context; }

static const DrexOperatorV1 *describe(void *context, uint32_t index) {
    (void)context;
    return index == 0 ? &kParity : NULL;
}

const DrexOperatorLibraryV1 *drex_operator_library_v1(void) {
    static const DrexOperatorLibraryV1 library = {
        DREX_OPERATOR_ABI_V1, sizeof(DrexOperatorLibraryV1), open_device, close_device, describe};
    return &library;
}
