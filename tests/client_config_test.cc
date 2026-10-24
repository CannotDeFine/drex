#include "client/client_config.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>

namespace {

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        char pattern[] = "/tmp/drex-client-config-XXXXXX";
        const char *created = mkdtemp(pattern);
        if (created != nullptr) {
            path_ = created;
        }
    }
    ~TemporaryDirectory() {
        if (!path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path_, ignored);
        }
    }
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    const std::filesystem::path &path() const { return path_; }

  private:
    std::filesystem::path path_;
};

bool TestConfiguration() {
    using drex::client::ClientConfigOptions;
    using drex::client::ResolveClientController;
    using drex::client::SaveClientController;
    TemporaryDirectory temporary;
    if (!Expect(!temporary.path().empty(), "create isolated config fixture")) {
        return false;
    }
    ClientConfigOptions options;
    options.home = temporary.path();
    bool ok = Expect(ResolveClientController(options).address == "127.0.0.1:8070",
                     "missing config should preserve the loopback default");
    ok &= Expect(!std::filesystem::exists(temporary.path() / ".config"),
                 "reading defaults must not create files");
    ok &= Expect(SaveClientController(options, "node.example:8070").ok() &&
                     ResolveClientController(options).address == "node.example:8070",
                 "save and reload the Controller address");
    const auto home_file = temporary.path() / ".config/drex/controller";
    const auto permissions = std::filesystem::status(home_file).permissions();
    ok &= Expect((permissions & (std::filesystem::perms::group_all |
                                 std::filesystem::perms::others_all)) ==
                     std::filesystem::perms::none,
                 "saved config must be private to the user");
    options.config_home = temporary.path() / "xdg";
    ok &= Expect(ResolveClientController(options).address == "127.0.0.1:8070",
                 "XDG_CONFIG_HOME should select a separate config location");
    ok &= Expect(SaveClientController(options, "[::1]:8071").ok() &&
                     ResolveClientController(options).address == "[::1]:8071",
                 "support bracketed IPv6 addresses");
    options.environment_address = "environment.example:8072";
    ok &= Expect(ResolveClientController(options).address == options.environment_address,
                 "environment should override saved config");
    options.explicit_address = "explicit.example:8073";
    ok &= Expect(ResolveClientController(options).address == options.explicit_address,
                 "the explicit flag should override environment");
    options.explicit_address.clear();
    options.environment_address.clear();
    for (const std::string address : {"", "localhost", "host:0", "host:65536",
                                      "host:-1", "host:80x", "https://host:8070",
                                      "host:8070\nextra", "[bad]:8070", "::1:8070",
                                      "host name:8070", "host:8070\"",
                                      "host:8070\n"}) {
        ok &= Expect(!SaveClientController(options, address).ok() &&
                         ResolveClientController(options).address == "[::1]:8071",
                     "invalid writes must leave the previous address intact");
    }
    const auto file = options.config_home / "drex/controller";
    const std::string embedded_nul = std::string("[::1") + '\0' + "ignored]:8070";
    ok &= Expect(!SaveClientController(options, embedded_nul).ok(),
                 "IPv6 parsing must not hide embedded NUL bytes");
    {
        std::ofstream output(file);
        output << "broken configuration";
    }
    ok &= Expect(!ResolveClientController(options).ok(),
                 "malformed saved config must not silently select another Controller");
    options.explicit_address = "override.example:8070";
    ok &= Expect(ResolveClientController(options).ok(),
                 "an explicit flag should bypass malformed lower-priority config");
    options.explicit_address.clear();
    {
        std::ofstream output(file);
        output << std::string(2'000, 'x');
    }
    ok &= Expect(!ResolveClientController(options).ok(),
                 "oversized config reads must be bounded");
    ok &= Expect(SaveClientController(options, "repaired.example:8070").ok() &&
                     ResolveClientController(options).address == "repaired.example:8070",
                 "set should repair a malformed file atomically");
    const auto repaired_directory = options.config_home / "drex";
    std::size_t file_count = 0;
    for (const auto &entry : std::filesystem::directory_iterator(repaired_directory)) {
        (void)entry;
        ++file_count;
    }
    ok &= Expect(file_count == 1, "successful writes must not leak temporary files");
    options.config_home = home_file;
    ok &= Expect(!SaveClientController(options, "host:8070").ok(),
                 "a file in the config directory path should report a write error");
    options.config_home = "relative-xdg";
    ok &= Expect(ResolveClientController(options).address == "node.example:8070",
                 "relative XDG paths should fall back to absolute HOME");
    options.home.clear();
    ok &= Expect(ResolveClientController(options).address == "127.0.0.1:8070" &&
                     !SaveClientController(options, "host:8070").ok(),
                 "missing user directories should allow queries but reject saving");
    return ok;
}

} // namespace

int main() {
    if (TestConfiguration()) {
        std::cout << "client_config_test: PASS\n";
        return 0;
    }
    return 1;
}
