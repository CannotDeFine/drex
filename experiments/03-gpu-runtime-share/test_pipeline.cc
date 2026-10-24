#include "completion_pipeline.h"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void Expect(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void CheckPipeline() {
    using drex::experiment::CompletionPipeline;
    for (std::size_t depth : {0, 1, 65}) {
        bool rejected = false;
        try {
            CompletionPipeline invalid(depth);
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        Expect(rejected, "invalid depth must be rejected");
    }
    CompletionPipeline pipeline(3);
    std::vector<bool> pending(3, false);
    std::size_t queued = 0;
    const auto submit = [&](std::size_t slot) {
        Expect(!pending[slot], "must not overwrite an in-flight event");
        pending[slot] = true;
        ++queued;
    };
    const auto wait = [&](std::size_t slot) {
        Expect(pending[slot], "must wait for a previously submitted batch");
        Expect(queued == 3, "pipeline must stay full between observations");
        pending[slot] = false;
        --queued;
        Expect(queued > 0, "observing one completion must leave queued work");
    };
    bool rejected = false;
    try {
        pipeline.CompleteAndRefill(wait, submit);
    } catch (const std::logic_error &) {
        rejected = true;
    }
    Expect(rejected, "completion before priming must fail");
    pipeline.Prime(submit);
    Expect(pipeline.completed() == 0, "submitting work must not count as completed work");
    for (std::size_t index = 0; index < 20; ++index) {
        pipeline.CompleteAndRefill([&](std::size_t slot) {
            Expect(slot == index % 3, "completion events must be observed in stream order");
            wait(slot);
        },
                                   submit);
        Expect(pipeline.completed() == index + 1, "count only successfully observed events");
        Expect(pipeline.submitted() == pipeline.completed() + 3, "bound the unmeasured tail");
    }
    rejected = false;
    try {
        pipeline.Prime(submit);
    } catch (const std::logic_error &) {
        rejected = true;
    }
    Expect(rejected, "re-priming a live pipeline must fail");
    const auto before = pipeline.completed();
    try {
        pipeline.CompleteAndRefill([](std::size_t) { throw std::runtime_error("event failure"); }, submit);
    } catch (const std::runtime_error &) {
    }
    Expect(pipeline.completed() == before, "failed event observation must not inflate throughput");
    for (std::size_t depth : {2, 8, 64}) {
        CompletionPipeline bounded(depth);
        std::vector<bool> active(depth, false);
        const auto enqueue = [&](std::size_t slot) {
            Expect(!active[slot], "live slot must not be overwritten at any supported depth");
            active[slot] = true;
        };
        bounded.Prime(enqueue);
        for (std::size_t index = 0; index < depth * 3; ++index) {
            bounded.CompleteAndRefill([&](std::size_t slot) {
                Expect(slot == index % depth && active[slot], "ring order must hold across wraps");
                active[slot] = false;
            },
                                      enqueue);
            Expect(bounded.submitted() - bounded.completed() == depth, "tail must remain bounded");
        }
    }
}
} // namespace

int main() {
    try {
        CheckPipeline();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
