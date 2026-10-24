#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace drex {
namespace experiment {

// A slot can be reused only after its previous completion has been observed.
class CompletionPipeline {
  public:
    explicit CompletionPipeline(std::size_t depth) : depth_(depth) {
        if (depth < 2 || depth > 64) {
            throw std::invalid_argument("pipeline depth must be between 2 and 64");
        }
    }

    template <typename Submit>
    void Prime(Submit submit) {
        if (started_) {
            throw std::logic_error("pipeline is already started");
        }
        started_ = true;
        for (std::size_t slot = 0; slot < depth_; ++slot) {
            submit(slot);
            ++submitted_;
        }
    }

    template <typename Wait, typename Submit>
    void CompleteAndRefill(Wait wait, Submit submit) {
        if (!started_) {
            throw std::logic_error("pipeline has not started");
        }
        wait(head_);
        ++completed_;
        submit(head_);
        ++submitted_;
        head_ = (head_ + 1) % depth_;
    }

    std::uint64_t completed() const { return completed_; }
    std::uint64_t submitted() const { return submitted_; }

  private:
    std::size_t depth_;
    std::size_t head_{0};
    std::uint64_t completed_{0};
    std::uint64_t submitted_{0};
    bool started_{false};
};

} // namespace experiment
} // namespace drex
