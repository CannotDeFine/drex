#include "client/compute_stream.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <istream>
#include <limits>
#include <ostream>
#include <stdexcept>

namespace drex::client {
namespace {
std::streamsize Bytes(std::size_t count) {
    if (count > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()) / sizeof(float)) {
        throw std::invalid_argument("float frame too large");
    }
    return static_cast<std::streamsize>(count * sizeof(float));
}
} // namespace

ComputeStream::ComputeStream(std::istream &input, std::ostream &output, bool binary)
    : input_(input), output_(output), binary_(binary) {
    const std::uint32_t one = 1;
    if (binary && (sizeof(float) != 4 || !std::numeric_limits<float>::is_iec559 ||
                   *reinterpret_cast<const unsigned char *>(&one) != 1)) {
        throw std::invalid_argument("--f32 requires little-endian IEEE 754 single precision");
    }
}

void ComputeStream::Read(std::vector<float> &values) {
    if (binary_) {
        const auto bytes = Bytes(values.size());
        if (!input_.read(reinterpret_cast<char *>(values.data()), bytes)) {
            throw std::invalid_argument("incomplete little-endian FP32 input block");
        }
        if (!std::all_of(values.begin(), values.end(), [](float x) { return std::isfinite(x); })) {
            throw std::invalid_argument("expected finite FP32 input");
        }
        return;
    }
    for (auto &value : values) {
        if (!(input_ >> value) || !std::isfinite(value)) {
            throw std::invalid_argument("expected complete, finite row-major input on stdin");
        }
    }
}

bool ComputeStream::More() {
    if (!binary_) {
        input_ >> std::ws;
    }
    // Never skip a byte in a binary block: even 0x0a can be the first byte.
    if (input_.peek() != std::char_traits<char>::eof()) {
        return true;
    }
    if (!input_.eof() || input_.bad()) {
        throw std::runtime_error("cannot read matrix input");
    }
    return false;
}

void ComputeStream::Write(const std::vector<float> &values, std::uint32_t rows, std::uint32_t columns) {
    if (values.size() != static_cast<std::size_t>(rows) * columns) {
        throw std::runtime_error("unexpected result size");
    }
    if (binary_) {
        output_.write(reinterpret_cast<const char *>(values.data()), Bytes(values.size()));
    } else {
        output_ << std::setprecision(std::numeric_limits<float>::max_digits10);
        for (std::size_t i = 0; i < values.size(); ++i) {
            output_ << values[i] << ((i + 1) % columns == 0 ? '\n' : ' ');
        }
    }
    if (!output_.flush()) {
        throw std::runtime_error("cannot write matrix output");
    }
}

} // namespace drex::client
