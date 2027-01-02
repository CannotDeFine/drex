#pragma once

#include "drex/compute/v1/compute.pb.h"

#include <optional>

namespace drex::compute {

// The relay and a directly serving Agent account for operations the same
// way. Empty for an operation that only manages the session.
inline std::optional<v1::Progress> ProgressOf(const v1::ComputeRequest &request, const v1::ComputeResponse &reply) {
    int elements = 0;
    std::size_t bytes = 0;
    bool batch = true;
    if (request.has_upload()) {
        elements = request.upload().values_size();
        batch = false;
    } else if (request.has_open_operator()) {
        bytes = request.open_operator().config().size();
        batch = false;
    } else if (request.has_search()) {
        elements = request.search().values_size();
    } else if (request.has_apply()) {
        elements = request.apply().values_size();
    } else if (request.has_iterate()) {
        elements = request.iterate().initial().values_size();
    } else if (request.has_run_operator()) {
        bytes = request.run_operator().input().size();
    } else if (!request.has_wait()) {
        return std::nullopt;
    }
    v1::Progress progress;
    progress.set_task_id(request.task_id());
    progress.set_allocation_id(request.allocation_id());
    progress.set_lease_generation(request.lease_generation());
    progress.set_input_bytes(bytes + static_cast<std::size_t>(elements) * sizeof(float));
    progress.set_completed_batch(batch);
    if (batch) {
        *progress.mutable_metrics() = reply.metrics();
        // A search ranks candidates and never advises its caller.
        progress.set_request_yield_hint(request.request_yield_hint() && !request.has_search());
    }
    return progress;
}

} // namespace drex::compute
