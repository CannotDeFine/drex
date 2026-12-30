// Deliberately separate from the provider. Agent startup must never
// replace another user's application image or flash a platform.
#include "board.h"

#include <charconv>
#include <iostream>
#include <string_view>

namespace {

bool Idle(const std::filesystem::path &file) {
    std::ifstream input(file);
    bool no_contexts = false;
    bool no_execs = false;
    for (std::string line; std::getline(input, line);) {
        const auto value = line.find_first_not_of(" \t", line.find(':') + 1);
        const bool zero = value != std::string::npos && line.substr(value) == "0";
        if (line.rfind("contexts:", 0) == 0) {
            no_contexts = zero;
        } else if (line.rfind("outstanding execs:", 0) == 0) {
            no_execs = zero;
        }
    }
    return no_contexts && no_execs;
}

} // namespace

int main(int argc, char **argv) {
    try {
        using drex::u55c::Require;
        const bool load = argc == 6 && std::string_view(argv[2]) == "--load";
        Require(argc == 2 || load, "usage: drex-u55c ORDINAL [--load /path/to/drex_matmul.xclbin BDF CURRENT_UUID]");
        const std::string_view argument(argv[1]);
        unsigned ordinal = 0;
        const auto end = argument.data() + argument.size();
        const auto parsed = std::from_chars(argument.data(), end, ordinal);
        Require(parsed.ec == std::errc{} && parsed.ptr == end, "invalid device ordinal");
        drex::u55c::Board board(ordinal);
        const auto current = board.device.get_xclbin_uuid().to_string();
        const auto stat = board.sysfs / "kdsstat";
        std::cout << board.model << "  " << board.bdf << "  " << current
                  << "  " << (Idle(stat) ? "idle" : "busy or unknown") << '\n';
        if (load) {
            Require(board.bdf == argv[4] && current == argv[5], "device or existing image changed");
            const auto image = drex::u55c::Image(argv[3]);
            Require(Idle(stat) && board.device.get_xclbin_uuid().to_string() == current,
                    "device not idle or existing image changed");
            const auto loaded = board.device.load_xclbin(image);
            Require(loaded == image.get_uuid() && board.device.get_xclbin_uuid() == loaded, "image mismatch");
            std::cout << "Loaded drex_matmul  " << loaded.to_string() << '\n';
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "drex-u55c: " << error.what() << '\n';
        return 1;
    }
}
