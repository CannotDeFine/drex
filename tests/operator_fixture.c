/* Misbehaving operators for tests. The ordinal selects what goes wrong. */
#include "compute/operator_v1.h"

#include <string.h>
#include <time.h>

enum { GOOD,
       WRONG_SAMPLE,
       BAD_NAME,
       ENDLESS,
       BAD_OUTPUT_SIZE,
       NEEDS_PRIMITIVES,
       DUPLICATE,
       NO_OPERATORS,
       OVERSIZED_LIMIT,
       MODES };

static int state;

static int32_t create(void *context, const DrexPrimitivesV1 *primitives, const void *config, uint64_t bytes, void **instance) {
    (void)config;
    (void)bytes;
    (void)context;
    if (primitives != NULL) {
        void *buffer = NULL;
        /* Everything here must be refused without reaching the device. */
        const float value = 1.0F;
        float copy = 0.0F;
        if (primitives->allocate(primitives->device, 1ULL << 40, &buffer) == 0 ||
            primitives->upload(primitives->device, &state, &value, 1) == 0 ||
            primitives->download(primitives->device, &copy, NULL, 1) == 0 ||
            primitives->allocate(primitives->device, 4, &buffer) != 0 ||
            primitives->upload(primitives->device, buffer, &value, 5) == 0 ||
            primitives->matmul(primitives->device, buffer, buffer, buffer, 2, 2, 2) == 0) {
            return -7;
        }
        /* Left allocated on purpose: the session owns what an operator leaks. */
    }
    *instance = &state;
    return 0;
}

static void destroy(void *instance) { (void)instance; }

/* Input byte: number of 20 ms steps before the answer. 255 fails at once
 * and 254 answers with everything it may. */
static int32_t slow(void *instance, DrexOperatorCallV1 *call) {
    (void)instance;
    const unsigned char steps = call->input_bytes == 0 ? 0 : *(const unsigned char *)call->input;
    if (steps == 255) {
        return -3;
    }
    if (steps == 254) {
        memset(call->output, 'x', call->output_capacity);
        call->output_bytes = call->output_capacity;
        return DREX_OPERATOR_DONE;
    }
    if (call->step < steps) {
        const struct timespec pause = {0, 20000000};
        nanosleep(&pause, NULL);
        return DREX_OPERATOR_MORE;
    }
    memcpy(call->output, "done", 4);
    call->output_bytes = 4;
    return DREX_OPERATOR_DONE;
}

static int32_t endless(void *instance, DrexOperatorCallV1 *call) {
    (void)instance;
    (void)call;
    return DREX_OPERATOR_MORE;
}

static int32_t oversized(void *instance, DrexOperatorCallV1 *call) {
    (void)instance;
    call->output_bytes = call->output_capacity + 1;
    return DREX_OPERATOR_DONE;
}

static int32_t open_device(const char *kind, uint32_t ordinal, const char *uid, void **context, DrexDeviceInfoV1 *info) {
    static uint32_t modes[MODES];
    if (ordinal >= MODES) {
        return -1;
    }
    if (uid == NULL) {
        info->kind = kind;
        info->vendor = "DReX test";
        info->model = "operator fixture";
        info->uid = "fixture-0";
        info->usable_bytes = 64ULL << 20;
        info->hardware_backed = 0;
    }
    modes[ordinal] = ordinal;
    *context = &modes[ordinal];
    return 0;
}

static void close_device(void *context) { (void)context; }

static const DrexOperatorV1 *describe(void *context, uint32_t index) {
    static DrexOperatorV1 operator_table;
    const uint32_t mode = *(const uint32_t *)context;
    if (index >= (mode == DUPLICATE ? 2U : 1U) || mode == NO_OPERATORS) {
        return NULL;
    }
    operator_table = (DrexOperatorV1){
        .name = mode == BAD_NAME ? "Not Valid" : "test.slow",
        .version = 3,
        .native = mode == NEEDS_PRIMITIVES ? 0 : 1,
        .max_input_bytes = mode == OVERSIZED_LIMIT ? 1ULL << 30 : 16,
        .max_output_bytes = 2ULL << 20,
        .create = create,
        .destroy = destroy,
        .step = mode == ENDLESS ? endless : (mode == BAD_OUTPUT_SIZE ? oversized : slow),
        .sample_input = {"\1", 1},
        .sample_output = {mode == WRONG_SAMPLE ? "fail" : "done", 4},
    };
    return &operator_table;
}

const DrexOperatorLibraryV1 *drex_operator_library_v1(void) {
    static const DrexOperatorLibraryV1 library = {
        DREX_OPERATOR_ABI_V1, sizeof(DrexOperatorLibraryV1), open_device, close_device, describe};
    return &library;
}
