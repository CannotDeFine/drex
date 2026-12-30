// CPU-only fixture for the public C header. Never advertises real hardware.
#include "compute/provider_v1.h"

#include <stdlib.h>
#include <string.h>

struct Device {
    uint32_t mode;
    char kind[16];
};

struct Buffer {
    uint64_t count;
    float data[];
};

static int32_t open_device(const char *kind, uint32_t ordinal, void **context, DrexDeviceInfoV1 *info) {
    if (strlen(kind) >= 16 || ordinal > 7) {
        return -1;
    }
    struct Device *device = calloc(1, sizeof(*device));
    if (device == NULL) {
        return -1;
    }
    device->mode = ordinal;
    memcpy(device->kind, kind, strlen(kind) + 1);
    info->kind = ordinal == 1 ? "wrong-kind" : device->kind;
    info->vendor = "DReX test";
    info->uid = "test-001";
    info->model = "C adapter fixture";
    info->usable_bytes = ordinal == 2 ? 4096 : 8388608;
    info->hardware_backed = 0;
    info->device_timer = ordinal == 4 || ordinal == 5;
    *context = device;
    return 0;
}

static int32_t allocate(void *context, uint64_t count, void **output) {
    const struct Device *device = context;
    if (device->mode == 6) {
        *output = NULL;
        return 0;
    }
    if (count > 262144) {
        return -1;
    }
    struct Buffer *buffer = calloc(1, sizeof(*buffer) + (size_t)count * sizeof(float));
    if (buffer == NULL) {
        return -1;
    }
    buffer->count = count;
    *output = buffer;
    return 0;
}

static void release(void *context, void *buffer) {
    (void)context;
    free(buffer);
}

static int32_t upload(void *context, void *destination, const float *source, uint64_t count) {
    struct Buffer *buffer = destination;
    const struct Device *device = context;
    if (buffer->count != count || device->mode == 7) {
        return -1;
    }
    memcpy(buffer->data, source, (size_t)count * sizeof(float));
    return 0;
}

static int32_t download(void *context, float *destination, const void *source, uint64_t count) {
    (void)context;
    const struct Buffer *buffer = source;
    if (buffer->count != count) {
        return -1;
    }
    memcpy(destination, buffer->data, (size_t)count * sizeof(float));
    return 0;
}

static int32_t matmul(void *context, const void *left, const void *right, void *output,
                      uint32_t first, uint32_t rows, uint32_t inner, uint32_t columns, uint64_t *ns) {
    const struct Device *device = context;
    const struct Buffer *a = left;
    const struct Buffer *b = right;
    struct Buffer *c = output;
    if (device->mode == 3) {
        first = 0;
    }
    if ((uint64_t)(first + rows) * inner > a->count || (uint64_t)inner * columns != b->count ||
        (uint64_t)(first + rows) * columns > c->count) {
        return -1;
    }
    for (uint32_t i = first; i < first + rows; ++i) {
        for (uint32_t j = 0; j < columns; ++j) {
            float value = 0;
            for (uint32_t k = 0; k < inner; ++k) {
                value += a->data[i * inner + k] * b->data[k * columns + j];
            }
            c->data[i * columns + j] = value;
        }
    }
    *ns = device->mode == 5 ? 1234 : 0;
    return 0;
}

const DrexComputeProviderV1 *drex_compute_provider_v1(void) {
    static const DrexComputeProviderV1 api = {
        DREX_COMPUTE_PROVIDER_ABI_V1, sizeof(DrexComputeProviderV1), open_device, free,
        allocate, release, upload, download, matmul};
    return &api;
}
