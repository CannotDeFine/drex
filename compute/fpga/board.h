#pragma once

#include <xrt/xrt_device.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace drex::u55c {

inline void Require(bool ok, const char *reason) {
    if (!ok) {
        throw std::runtime_error(reason);
    }
}

inline std::string ReadLine(const std::filesystem::path &file) {
    std::ifstream input(file);
    std::string line;
    Require(std::getline(input, line) && !line.empty(), "missing XRT sysfs attribute");
    return line;
}

// Use the hardware serial, not an ordinal, PCI location or the shell UUID
// (identical across multiple boards of this model).
struct Board {
    xrt::device device;
    std::string bdf;
    std::filesystem::path sysfs;
    std::string serial;
    std::string model;

    explicit Board(unsigned ordinal) {
        Require(std::getenv("XCL_EMULATION_MODE") == nullptr, "hardware only; unset XCL_EMULATION_MODE");
        device = xrt::device(ordinal);
        bdf = device.get_info<xrt::info::device::bdf>();
        sysfs = std::filesystem::path("/sys/bus/pci/devices") / bdf;
        Require(ReadLine(sysfs / "vendor") == "0x10ee" && ReadLine(sysfs / "device") == "0x505d",
                "not a U55C user function");
        for (const auto &entry : std::filesystem::directory_iterator(sysfs)) {
            if (entry.path().filename().string().rfind("xmc.u.", 0) == 0) {
                model = ReadLine(entry.path() / "bd_name");
                serial = ReadLine(entry.path() / "serial_num");
                break;
            }
        }
        Require(model.find("U55C") != std::string::npos && !serial.empty(), "cannot identify U55C");
    }
};

inline xrt::xclbin Image(const std::string &path) {
    Require(std::filesystem::path(path).is_absolute(), "expected absolute path to DReX xclbin");
    xrt::xclbin image(path);
    Require(image.get_target_type() == xrt::xclbin::target_type::hw && image.get_uuid() &&
                image.get_xsa_name().find("xilinx_u55c_") == 0,
            "expected hardware image for U55C");
    const auto kernels = image.get_kernels();
    Require(kernels.size() == 1 && kernels.front().get_name() == "drex_matmul" &&
                kernels.front().get_args().size() == 7,
            "unexpected kernel or argument count");
    return image;
}

} // namespace drex::u55c
