#pragma once

#include <cstdint>
#include <iosfwd>
#include <vector>

namespace drex::client {

// Local CLI pipes only. Shapes determine the exact frame lengths.
// RPC payloads remain the same protobuf float arrays for both encodings.
class ComputeStream {
  public:
    ComputeStream(std::istream &input, std::ostream &output, bool binary);
    void Read(std::vector<float> &values);
    [[nodiscard]] bool More();
    void Write(const std::vector<float> &values, std::uint32_t rows, std::uint32_t columns);

  private:
    std::istream &input_;
    std::ostream &output_;
    bool binary_;
};

} // namespace drex::client
