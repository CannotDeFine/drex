#include "compute/operator_registry.h"

#include "common/control_limits.h"
#include "compute/device_info.h"
#include "compute/shape.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <utility>

namespace drex::compute {
namespace {

struct Unload {
    void operator()(void *handle) const { (void)dlclose(handle); }
};

// The device side of one operator instance. Handles are checked on every
// call, and whatever an operator leaves behind is released with it.
class Primitives {
  public:
    explicit Primitives(Backend &backend)
        : backend_(backend), table_{sizeof(DrexPrimitivesV1), static_cast<std::uint32_t>(kMaxDimension), this, Allocate, Release, Upload, Download, Matmul} {}
    Primitives(const Primitives &) = delete;
    Primitives &operator=(const Primitives &) = delete;

    [[nodiscard]] const DrexPrimitivesV1 *Table() const { return backend_.HasPrimitives() ? &table_ : nullptr; }
    // The device error behind a failed step is more useful than its code.
    void Rethrow() {
        if (auto error = std::exchange(error_, nullptr)) {
            std::rethrow_exception(error);
        }
    }

  private:
    struct Buffer {
        Memory data;
        std::size_t elements;
    };

    template <class Func>
    static std::int32_t Guard(void *device, Func call) noexcept {
        auto &self = *static_cast<Primitives *>(device);
        try {
            call(self);
            return 0;
        } catch (...) {
            self.error_ = std::current_exception();
            return -1;
        }
    }

    const Buffer &Find(const void *handle, std::uint64_t elements) const {
        const auto found = buffers_.find(handle);
        if (found == buffers_.end() || elements == 0 || elements > found->second.elements) {
            throw std::invalid_argument("operator used an invalid device buffer or size");
        }
        return found->second;
    }

    static std::int32_t Allocate(void *device, std::uint64_t elements, void **buffer) {
        return Guard(device, [&](Primitives &self) {
            if (buffer == nullptr || elements == 0 || elements > (kSessionBytes - self.bytes_) / sizeof(float)) {
                throw std::invalid_argument("operator exceeds session device memory");
            }
            auto data = self.backend_.Allocate(elements);
            auto *handle = data.get();
            self.buffers_.try_emplace(handle, Buffer{std::move(data), elements});
            self.bytes_ += elements * sizeof(float);
            *buffer = handle;
        });
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): operator_v1.h fixes the callback signature.
    static void Release(void *device, void *buffer) {
        auto &self = *static_cast<Primitives *>(device);
        const auto found = self.buffers_.find(buffer);
        if (found != self.buffers_.end()) {
            self.bytes_ -= found->second.elements * sizeof(float);
            self.buffers_.erase(found);
        }
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): operator_v1.h fixes the callback signature.
    static std::int32_t Upload(void *device, void *buffer, const float *host, std::uint64_t elements) {
        return Guard(device, [&](const Primitives &self) {
            self.backend_.Upload(self.Find(buffer, elements).data.get(), host, elements);
        });
    }

    static std::int32_t Download(void *device, float *host, const void *buffer, std::uint64_t elements) {
        return Guard(device, [&](const Primitives &self) {
            self.backend_.Download(host, self.Find(buffer, elements).data.get(), elements);
        });
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): operator_v1.h fixes the callback signature.
    static std::int32_t Matmul(void *device, const void *left, const void *right, void *output,
                               std::uint32_t rows, std::uint32_t inner, std::uint32_t columns) {
        return Guard(device, [&](const Primitives &self) {
            if (rows > kMaxDimension || inner > kMaxDimension || columns > kMaxDimension ||
                output == left || output == right) {
                throw std::invalid_argument("operator requested an unsupported product");
            }
            self.backend_.Matmul({self.Find(left, std::uint64_t{rows} * inner).data.get(),
                                  self.Find(right, std::uint64_t{inner} * columns).data.get(),
                                  self.Find(output, std::uint64_t{rows} * columns).data.get(),
                                  {rows, inner, columns}});
        });
    }

    Backend &backend_;
    DrexPrimitivesV1 table_;
    std::map<const void *, Buffer> buffers_;
    std::size_t bytes_{0};
    std::exception_ptr error_;
};

bool ValidBytes(const DrexBytesV1 &bytes) {
    return bytes.size <= kMaxOperatorBytes && (bytes.size == 0 || bytes.data != nullptr);
}

std::string_view View(const DrexBytesV1 &bytes) {
    return {static_cast<const char *>(bytes.data), bytes.size};
}

std::string CheckedName(const DrexOperatorV1 &api) {
    const auto length = api.name == nullptr ? 0 : strnlen(api.name, kMaxOperatorName + 1);
    std::string name(api.name == nullptr ? "" : api.name, length);
    const bool valid = length != 0 && length <= kMaxOperatorName &&
                       std::all_of(name.begin(), name.end(), [](char c) {
                           return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
                       });
    if (!valid) {
        throw std::runtime_error("operator library declares an invalid operator name");
    }
    if (api.version == 0 || api.native > 1 || !api.create || !api.destroy || !api.step ||
        api.max_input_bytes == 0 || api.max_input_bytes > kMaxOperatorBytes ||
        api.max_output_bytes == 0 || api.max_output_bytes > kMaxOperatorBytes ||
        !ValidBytes(api.sample_config) || !ValidBytes(api.sample_input) || !ValidBytes(api.sample_output) ||
        api.sample_input.size > api.max_input_bytes || api.sample_output.size > api.max_output_bytes) {
        throw std::runtime_error("operator " + name + " has an invalid v1 description");
    }
    return name;
}

} // namespace

struct OperatorRegistry::Library {
    Library(const std::string &path, const std::string &kind, std::uint32_t ordinal, const char *uid,
            DrexDeviceInfoV1 *info) {
        if (!std::filesystem::path(path).is_absolute() || !std::filesystem::is_regular_file(path)) {
            throw std::invalid_argument("operator library must be an absolute path to a local file");
        }
        module.reset(dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL));
        if (!module) {
            throw std::runtime_error("cannot load operator library " + path);
        }
        const auto entry = reinterpret_cast<decltype(&drex_operator_library_v1)>(
            dlsym(module.get(), "drex_operator_library_v1"));
        api = entry == nullptr ? nullptr : entry();
        if (!api || api->abi_version != DREX_OPERATOR_ABI_V1 || api->struct_bytes < sizeof(DrexOperatorLibraryV1) ||
            !api->open || !api->close || !api->describe) {
            throw std::runtime_error("invalid operator library v1 interface");
        }
        if (api->open(kind.c_str(), ordinal, uid, &context, info) != 0) {
            throw std::runtime_error("operator library cannot serve device " + kind);
        }
        opened = true;
    }
    Library(const Library &) = delete;
    Library &operator=(const Library &) = delete;
    ~Library() {
        if (opened) {
            api->close(context);
        }
    }

    std::unique_ptr<void, Unload> module;
    const DrexOperatorLibraryV1 *api{nullptr};
    void *context{nullptr};
    bool opened{false};
};

namespace {

// Keeps the library, and the device buffers, alive past the operator state.
class Instance final : public OperatorInstance {
  public:
    Instance(std::shared_ptr<void> library, void *context, const DrexOperatorV1 &api, Backend &backend,
             std::string_view config)
        : library_(std::move(library)), api_(api), primitives_(backend), state_(nullptr, api.destroy),
          output_(api.max_output_bytes, '\0') {
        void *state = nullptr;
        const auto code = api.create(context, primitives_.Table(), config.data(), config.size(), &state);
        if (code != 0) {
            primitives_.Rethrow();
            throw std::invalid_argument(std::string("operator ") + api.name + " rejected its configuration (" +
                                        std::to_string(code) + ")");
        }
        if (state == nullptr) {
            throw std::runtime_error(std::string("operator ") + api.name + " returned no state");
        }
        state_.reset(state);
    }

    void Begin(std::string_view input) override {
        if (input.size() > api_.max_input_bytes) {
            throw std::invalid_argument(std::string("input exceeds the limit of operator ") + api_.name);
        }
        input_ = input;
        call_ = {input_.data(), input_.size(), output_.data(), output_.size(), 0, 0};
    }

    bool Step() override {
        const auto code = api_.step(state_.get(), &call_);
        if (code != DREX_OPERATOR_DONE && code != DREX_OPERATOR_MORE) {
            primitives_.Rethrow();
            throw std::runtime_error(std::string("operator ") + api_.name + " failed (" + std::to_string(code) + ")");
        }
        ++call_.step;
        if (code == DREX_OPERATOR_MORE) {
            if (call_.step >= kMaxOperatorSteps) {
                throw std::runtime_error(std::string("operator ") + api_.name + " exceeded its step limit");
            }
            return false;
        }
        if (call_.output_bytes > output_.size()) {
            throw std::runtime_error(std::string("operator ") + api_.name + " reported an invalid output size");
        }
        return true;
    }

    std::string TakeOutput() override { return output_.substr(0, call_.output_bytes); }

  private:
    std::shared_ptr<void> library_;
    const DrexOperatorV1 &api_;
    Primitives primitives_;
    std::unique_ptr<void, void (*)(void *)> state_;
    std::string input_;
    std::string output_;
    DrexOperatorCallV1 call_{};
};

// Identity only. Operators reach the device through their own library.
class OperatorDevice final : public Backend {
  public:
    OperatorDevice(std::string model, BoardInfo board) : model_(std::move(model)), board_(std::move(board)) {}
    std::string Model() const override { return model_; }
    std::optional<BoardInfo> Board() const override { return board_; }
    bool HasPrimitives() const override { return false; }
    Memory Allocate(std::size_t) override { return Unsupported(); }
    void Upload(void *, const float *, std::size_t) override { Unsupported(); }
    void Download(float *, const void *, std::size_t) override { Unsupported(); }
    void Matmul(const Slice &) override { Unsupported(); }

  private:
    [[noreturn]] static Memory Unsupported() {
        throw std::logic_error("this device only runs operators");
    }
    std::string model_;
    BoardInfo board_;
};

} // namespace

OperatorRegistry::OperatorRegistry(Backend &backend, const std::string &kind, std::uint32_t ordinal)
    : backend_(backend), kind_(kind), ordinal_(ordinal) {}

OperatorRegistry::~OperatorRegistry() = default;

void OperatorRegistry::Load(const std::string &path) {
    const auto board = backend_.Board();
    auto uid = board ? board->uid : backend_.GpuUuid();
    if (uid.empty()) {
        uid = kind_ + "-" + std::to_string(ordinal_);
    }
    DrexDeviceInfoV1 unused{};
    const auto library = std::make_shared<Library>(path, kind_, ordinal_, uid.c_str(), &unused);
    bool found = false;
    for (std::uint32_t index = 0;; ++index) {
        const auto *api = library->api->describe(library->context, index);
        if (api == nullptr) {
            break;
        }
        const auto name = CheckedName(*api);
        if (entries_.size() >= kMaxOperators) {
            throw std::runtime_error("an Agent can offer at most " + std::to_string(kMaxOperators) + " operators");
        }
        if (std::any_of(info_.begin(), info_.end(), [&](const auto &item) { return item.name == name; })) {
            throw std::runtime_error("operator " + name + " is offered more than once");
        }
        if (api->native == 0 && !backend_.HasPrimitives()) {
            throw std::runtime_error("operator " + name + " needs device primitives");
        }
        const Entry entry{library, api};
        const auto time = Verify(entry);
        entries_.push_back(entry);
        info_.push_back({name, api->version, api->native == 1, time});
        found = true;
    }
    if (!found) {
        throw std::runtime_error("operator library offers no operators for " + kind_);
    }
}

std::unique_ptr<OperatorInstance> OperatorRegistry::Create(const Entry &entry, std::string_view config) const {
    return std::make_unique<Instance>(entry.library, entry.library->context, *entry.api, backend_, config);
}

std::chrono::nanoseconds OperatorRegistry::Verify(const Entry &entry) const {
    const auto instance = Create(entry, View(entry.api->sample_config));
    auto best = std::chrono::nanoseconds::max();
    // Repeat to catch state that leaks from one call into the next, and to
    // leave one-time device setup out of the published time.
    for (int i = 0; i < 3; ++i) {
        const auto start = std::chrono::steady_clock::now();
        instance->Begin(View(entry.api->sample_input));
        while (!instance->Step()) {
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (instance->TakeOutput() != View(entry.api->sample_output)) {
            throw std::runtime_error(std::string("operator ") + entry.api->name + " failed its startup check");
        }
        best = std::min(best, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed));
    }
    return std::max(best, std::chrono::nanoseconds{1});
}

std::unique_ptr<OperatorInstance> OperatorRegistry::Open(const std::string &name, std::uint32_t version,
                                                         std::string_view config) const {
    for (std::size_t i = 0; i < info_.size(); ++i) {
        if (info_[i].name == name && info_[i].version == version) {
            return Create(entries_[i], config);
        }
    }
    throw std::invalid_argument("this device does not offer the requested operator");
}

std::unique_ptr<Backend> OperatorRegistry::MakeDevice(Target target, const std::string &path, std::uint32_t ordinal) {
    const auto kind = target.Name();
    DrexDeviceInfoV1 info{};
    // Read the identity and close again. Load() reopens the library with
    // this uid, so the same device must come back.
    const Library library(path, kind, ordinal, nullptr, &info);
    if (ReadDeviceText(info.kind, kMaxOperatorName + 16) != kind || info.hardware_backed != (target.simulated ? 0U : 1U)) {
        throw std::runtime_error("operator library returned an incompatible device or mode");
    }
    auto model = ReadDeviceText(info.model, control_limits::kMaximumModelBytes);
    BoardInfo board{std::move(target), ReadDeviceText(info.vendor, control_limits::kMaximumVendorBytes),
                    ReadDeviceText(info.uid, 192), info.usable_bytes};
    return std::make_unique<OperatorDevice>(std::move(model), std::move(board));
}

} // namespace drex::compute
