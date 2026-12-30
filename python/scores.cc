#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <cmath>
#include <cstring>
#include <limits>

namespace {

static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
constexpr Py_ssize_t kMaxBytes = Py_ssize_t{512} * 512 * 4;

float Read(const char *bytes) {
    float value = 0;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

PyObject *Finite(PyObject *, PyObject *args) {
    const char *bytes = nullptr;
    Py_ssize_t size = 0;
    if (!PyArg_ParseTuple(args, "y#:finite", &bytes, &size)) {
        return nullptr;
    }
    if (size <= 0 || size > kMaxBytes || size % 4 != 0) {
        PyErr_SetString(PyExc_ValueError, "expected a nonempty FP32 tile");
        return nullptr;
    }
    for (Py_ssize_t i = 0; i < size; i += 4) {
        if (!std::isfinite(Read(bytes + i))) {
            Py_RETURN_FALSE;
        }
    }
    Py_RETURN_TRUE;
}

// Private SDK contract: equal-sized native FP32 byte strings, one tile.
// Read/write by copy: a byte buffer need not be aligned for float access.
PyObject *Add(PyObject *, PyObject *args) {
    const char *left = nullptr;
    const char *right = nullptr;
    Py_ssize_t size = 0;
    Py_ssize_t other = 0;
    if (!PyArg_ParseTuple(args, "y#y#:add", &left, &size, &right, &other)) {
        return nullptr;
    }
    if (size != other || size <= 0 || size > kMaxBytes || size % 4 != 0) {
        PyErr_SetString(PyExc_ValueError, "expected two equal nonempty FP32 tiles");
        return nullptr;
    }
    PyObject *result = PyBytes_FromStringAndSize(nullptr, size);
    if (result == nullptr) {
        return nullptr;
    }
    char *dest = PyBytes_AsString(result);
    for (Py_ssize_t i = 0; i < size; i += 4) {
        // Match fsum followed by FP32 conversion, including positive
        // zero for two negative zeros. Non-finite inputs never cancel.
        const float sum = Read(left + i) + Read(right + i);
        if (!std::isfinite(sum)) {
            Py_DECREF(result);
            PyErr_SetString(PyExc_OverflowError, "non-finite sum of partial scores");
            return nullptr;
        }
        const float value = sum == 0 ? 0.0F : sum;
        std::memcpy(dest + i, &value, sizeof(value));
    }
    return result;
}

PyMethodDef methods[] = {
    {"finite", Finite, METH_VARARGS, "Check that all FP32 tile elements are finite."},
    {"add", Add, METH_VARARGS, "Add two native FP32 tiles, returning a byte string."},
    {nullptr, nullptr, 0, nullptr},
};

PyModuleDef module = {
    PyModuleDef_HEAD_INIT,
    "fp32",
    nullptr,
    0,
    methods,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

} // namespace

PyMODINIT_FUNC PyInit_fp32() {
    return PyModule_Create(&module);
}
