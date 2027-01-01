#include "compute/operations.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <set>
#include <stdexcept>
#include <utility>

namespace drex::compute {

Operations::Buffer &Operations::Lookup(std::uint32_t id) {
    if (id == 0 || id > buffers_.size()) {
        throw std::invalid_argument("unknown buffer");
    }
    return buffers_[id - 1];
}

void Operations::Submit(const v1::Matmul &op, const google::protobuf::RepeatedField<float> *left,
                        std::uint32_t steps) {
    if (steps == 0 || steps > kMaxSteps || (steps > 1 && (!left || op.inner() != op.columns()))) {
        throw std::invalid_argument("iteration requires 1..128 steps and a square transition matrix");
    }
    auto &a = Lookup(op.left());
    auto &b = Lookup(op.right());
    auto &c = Lookup(op.output());
    if ((left ? &a == &b : !a.initialized) || !b.initialized || &c == &a || &c == &b) {
        throw std::invalid_argument("matmul requires initialized inputs and a separate output");
    }
    const std::size_t m = op.rows();
    const std::size_t k = op.inner();
    const std::size_t n = op.columns();
    if (m == 0 || k == 0 || n == 0 || m > kMaxDimension || k > kMaxDimension ||
        n > kMaxDimension || a.size != m * k || b.size != k * n || c.size != m * n) {
        throw std::invalid_argument("invalid matrix dimensions or buffer sizes");
    }
    Pending work;
    work.return_product = left != nullptr;
    work.products.reserve(steps);
    for (std::uint32_t step = 0; step < steps; ++step) {
        auto &product = work.products.emplace_back(op);
        if (step % 2 != 0) {
            product.set_left(op.output());
            product.set_output(op.left());
        }
    }
    if (left) {
        if (static_cast<std::size_t>(left->size()) != a.size ||
            !std::all_of(left->begin(), left->end(), [](float x) { return std::isfinite(x); })) {
            throw std::invalid_argument("invalid apply input size or value");
        }
        a.initialized = false;
        backend_.Upload(a.data.get(), left->data(), a.size);
        // Iteration can overwrite both buffers. A failed intermediate
        // product must not expose a partial state through Download.
        a.initialized = steps == 1;
    }
    c.initialized = false;
    pending_.emplace(std::move(work));
    ++event_;
}

void Operations::Submit(const v1::Search &search) {
    const auto &rank = search.rank();
    const auto queries = search.has_query_count() ? search.query_count() : 1U;
    const int parts = search.query_buffers_size();
    const int tiles = search.candidates_size();
    if (queries == 0 || queries > kMaxQueryBatch ||
        parts == 0 || static_cast<std::uint32_t>(parts) > kMaxParts ||
        rank.parts() != static_cast<std::uint32_t>(parts) || tiles == 0 || tiles % parts != 0 ||
        tiles != rank.buffers_size() || static_cast<std::uint32_t>(tiles) > kMaxScoreBuffers ||
        rank.count() == 0 || rank.count() > kMaxRanked) {
        throw std::invalid_argument("invalid search tile layout");
    }
    // Validate the complete plan before mutating any buffer. No output may
    // alias another product's input, including across tiles.
    std::set<std::uint32_t> seen;
    auto unique = [&](std::uint32_t id) -> Buffer & {
        if (!seen.insert(id).second) {
            throw std::invalid_argument("duplicate buffer in search plan");
        }
        return Lookup(id);
    };
    std::size_t dimension = 0;
    for (const auto id : search.query_buffers()) {
        const auto &query = unique(id);
        if (query.size % queries != 0 || query.size / queries > kMaxDimension) {
            throw std::invalid_argument("invalid query part shape");
        }
        dimension += query.size;
    }
    if (dimension != static_cast<std::size_t>(search.values_size()) ||
        !std::all_of(search.values().begin(), search.values().end(), [](float value) { return std::isfinite(value); })) {
        throw std::invalid_argument("invalid query dimension or value");
    }
    Pending work;
    work.rank = rank;
    std::size_t height = 0;
    std::size_t candidates = 0;
    for (int i = 0; i < tiles; ++i) {
        const auto &data = unique(search.candidates(i));
        const auto &out = unique(rank.buffers(i));
        const auto query = search.query_buffers(i % parts);
        const auto width = Lookup(query).size / queries;
        if (i % parts == 0) {
            height = out.size / queries;
            candidates += height;
        }
        if (!data.initialized || height > kMaxDimension || out.size != height * queries || data.size != height * width) {
            throw std::invalid_argument("incompatible candidate tile");
        }
        auto &op = work.products.emplace_back();
        op.set_left(search.candidates(i));
        op.set_right(query);
        op.set_output(rank.buffers(i));
        op.set_rows(static_cast<std::uint32_t>(height));
        op.set_inner(static_cast<std::uint32_t>(width));
        op.set_columns(queries);
    }
    if (rank.count() > candidates) {
        throw std::invalid_argument("requested results exceed candidate count");
    }

    std::size_t offset = 0;
    for (const auto id : search.query_buffers()) {
        auto &buffer = Lookup(id);
        buffer.initialized = false;
        backend_.Upload(buffer.data.get(), search.values().data() + offset, buffer.size);
        buffer.initialized = true;
        offset += buffer.size;
    }
    for (const auto id : rank.buffers()) {
        Lookup(id).initialized = false;
    }
    pending_.emplace(std::move(work));
    ++event_;
}

bool Operations::HasWork() const {
    if (!pending_ || pending_->error) {
        return false;
    }
    return pending_->operator_call ? !pending_->operator_done : pending_->next < pending_->products.size();
}

bool Operations::WaitingFor(std::uint64_t event) const {
    return event == event_ && HasWork();
}

std::uint32_t Operations::SharedSliceRows(bool cuda) const {
    if (!pending_ || !HasWork()) {
        throw std::logic_error("no pending product to dispatch");
    }
    constexpr std::uint32_t kBaseRows = 32;
    // A search tile has at most 32 output columns, costing at most
    // 512*512*32 multiply-adds even when dispatched in full.
    static_assert(kMaxQueryBatch <= kBaseRows);
    // An operator bounds its own steps.
    if (IsSearch() || pending_->operator_call) {
        return static_cast<std::uint32_t>(kMaxDimension);
    }
    if (!cuda) {
        return kBaseRows;
    }
    // A chain has a scheduling boundary at every product. Amortize
    // CUDA Event synchronizations without reducing a long request to
    // fewer than 16 dispatches. Short requests keep 32-row slices.
    constexpr std::uint32_t kDispatches = 16;
    const auto &products = pending_->products;
    if (products.size() >= kDispatches) {
        return static_cast<std::uint32_t>(kMaxDimension);
    }
    const auto total = products.front().rows() * static_cast<std::uint32_t>(products.size());
    const auto tiles = std::max(1U, total / (kBaseRows * kDispatches));
    return tiles * kBaseRows;
}

std::chrono::nanoseconds Operations::RunSlice(std::uint32_t max_rows, bool contended) {
    if (!pending_ || !HasWork() || max_rows == 0) {
        throw std::logic_error("invalid compute slice");
    }
    auto &work = pending_.value();
    const auto charge = [&work, contended](std::chrono::nanoseconds elapsed) {
        const auto cost = std::max(std::chrono::nanoseconds{1}, elapsed);
        ++work.slices;
        work.elapsed += cost;
        if (contended) {
            work.contended += cost;
        }
        return cost;
    };
    try {
        if (work.operator_call) {
            const auto start = std::chrono::steady_clock::now();
            work.operator_done = operator_->Step();
            return charge(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start));
        }
        const auto &op = work.products.at(work.next);
        const auto count = std::min(max_rows, op.rows() - work.row);
        const auto elapsed = backend_.TimedMatmul({Lookup(op.left()).data.get(), Lookup(op.right()).data.get(), Lookup(op.output()).data.get(), {count, op.inner(), op.columns()}, work.row});
        work.row += count;
        if (work.row == op.rows()) {
            work.row = 0;
            ++work.next;
        }
        return charge(elapsed);
    } catch (...) {
        // Surface a backend failure only to the owner of this event.
        work.error = std::current_exception();
        return std::chrono::nanoseconds{1};
    }
}

Operations::Ranking Operations::CollectScores(const v1::TopK &op, std::uint32_t queries) {
    const auto buffers = static_cast<std::uint32_t>(op.buffers_size());
    if (op.parts() == 0 || op.parts() > kMaxParts || buffers == 0 ||
        buffers > kMaxScoreBuffers || buffers % op.parts() != 0 ||
        op.count() == 0 || op.count() > kMaxRanked) {
        throw std::invalid_argument("invalid score buffer layout or result count");
    }
    // Validate and size the whole snapshot before any transfers. Each
    // contiguous group of parts contributes to one row tile.
    std::size_t size = 0;
    std::size_t total = 0;
    std::uint32_t part = 0;
    for (const auto id : op.buffers()) {
        const auto &buffer = Lookup(id);
        if (!buffer.initialized || buffer.size > kMaxDimension * queries ||
            buffer.size % queries != 0 || (part != 0 && buffer.size != size)) {
            throw std::invalid_argument("uninitialized or incompatible score buffer");
        }
        if (part == 0) {
            size = buffer.size;
            total += size;
        }
        part = (part + 1) % op.parts();
    }
    if (op.count() > total / queries) {
        throw std::invalid_argument("requested results exceed candidate count");
    }

    Ranking ranking{std::vector<float>(total), queries, op.count()};
    std::vector<float> partial;
    auto *tile = ranking.scores.data();
    for (const auto id : op.buffers()) {
        const auto &buffer = Lookup(id);
        if (part == 0) {
            backend_.Download(tile, buffer.data.get(), buffer.size);
        } else {
            partial.resize(buffer.size);
            backend_.Download(partial.data(), buffer.data.get(), buffer.size);
            for (std::size_t i = 0; i < buffer.size; ++i) {
                tile[i] += partial[i];
            }
        }
        part = (part + 1) % op.parts();
        if (part == 0) {
            tile += buffer.size;
        }
    }
    return ranking;
}

void Operations::Ranking::WriteTo(v1::ComputeResponse &reply) const {
    if (!std::all_of(scores.begin(), scores.end(), [](float value) { return std::isfinite(value); })) {
        throw std::invalid_argument("non-finite score");
    }
    const auto candidates = scores.size() / queries;
    std::vector<std::uint32_t> order(candidates);
    for (std::uint32_t column = 0; column < queries; ++column) {
        const auto score = [&](std::uint32_t row) { return scores[row * queries + column]; };
        std::iota(order.begin(), order.end(), 0U);
        std::partial_sort(order.begin(), order.begin() + count, order.end(),
                          [&](auto i, auto j) {
                              return score(i) == score(j) ? i < j : score(i) > score(j);
                          });
        for (std::uint32_t i = 0; i < count; ++i) {
            auto &match = *reply.add_matches();
            match.set_index(order[i]);
            match.set_score(score(order[i]));
        }
    }
}

void Operations::Download(std::uint32_t id, v1::ComputeResponse &reply) {
    auto &buffer = Lookup(id);
    if (!buffer.initialized) {
        throw std::invalid_argument("buffer has not been initialized");
    }
    reply.mutable_values()->Resize(static_cast<int>(buffer.size), 0.0F);
    backend_.Download(reply.mutable_values()->mutable_data(), buffer.data.get(), buffer.size);
}

std::optional<Operations::Ranking> Operations::Execute(const v1::ComputeRequest &request, v1::ComputeResponse &reply) {
    if (request.has_wait()) {
        if (!pending_ || request.wait().event() != event_) {
            throw std::invalid_argument("unknown event");
        }
        if (HasWork()) {
            throw std::logic_error("event not ready");
        }
        const auto work = std::move(pending_.value());
        pending_.reset();
        if (work.error) {
            std::rethrow_exception(work.error);
        }
        auto *metrics = reply.mutable_metrics();
        metrics->set_compute_ns(static_cast<std::uint64_t>(work.elapsed.count()));
        metrics->set_contended_ns(static_cast<std::uint64_t>(work.contended.count()));
        metrics->set_slices(work.slices);
        if (work.operator_call) {
            // Steps can mix host work, transfers and device work.
            metrics->set_timer("host");
            reply.set_output(operator_->TakeOutput());
            return std::nullopt;
        }
        metrics->set_timer(backend_.TimingSource());
        std::uint64_t macs = 0;
        for (const auto &op : work.products) {
            macs += static_cast<std::uint64_t>(op.rows()) * op.inner() * op.columns();
            Lookup(op.output()).initialized = true;
        }
        metrics->set_macs(macs);
        if (work.rank.count() != 0) {
            return CollectScores(work.rank, work.products.front().columns());
        } else if (work.return_product) {
            Download(work.products.back().output(), reply);
        }
        return std::nullopt;
    }
    if (pending_) {
        throw std::invalid_argument("wait for the outstanding event first");
    }
    if (request.has_release()) {
        return std::nullopt;
    }
    if (request.has_open_operator()) {
        const auto &open = request.open_operator();
        if (operators_ == nullptr || operator_ || !buffers_.empty()) {
            throw std::invalid_argument("an operator must be the first and only one opened by its session");
        }
        operator_ = operators_->Open(open.name(), open.version(), open.config());
        return std::nullopt;
    }
    if (request.has_run_operator()) {
        if (!operator_) {
            throw std::invalid_argument("open an operator before running it");
        }
        operator_->Begin(request.run_operator().input());
        Pending work;
        work.operator_call = true;
        pending_.emplace(std::move(work));
        reply.set_event(++event_);
        return std::nullopt;
    }
    if (operator_ || !backend_.HasPrimitives()) {
        throw std::invalid_argument("matrix operations are not available in this session");
    }
    if (request.has_allocate()) {
        const std::size_t size = request.allocate().elements();
        if (size == 0 || size > kMaxElements || buffers_.size() >= kMaxBuffers ||
            size * sizeof(float) > kSessionBytes - bytes_) {
            throw std::invalid_argument("buffer exceeds session limits");
        }
        buffers_.push_back({backend_.Allocate(size), size});
        bytes_ += size * sizeof(float);
        reply.set_buffer(static_cast<std::uint32_t>(buffers_.size()));
    } else if (request.has_upload()) {
        const auto &op = request.upload();
        auto &buffer = Lookup(op.buffer());
        if (static_cast<std::size_t>(op.values_size()) != buffer.size) {
            throw std::invalid_argument("upload size differs from allocation");
        }
        buffer.initialized = false;
        backend_.Upload(buffer.data.get(), op.values().data(), buffer.size);
        buffer.initialized = true;
    } else if (request.has_matmul()) {
        Submit(request.matmul());
        reply.set_event(event_);
    } else if (request.has_top_k()) {
        return CollectScores(request.top_k());
    } else if (request.has_search()) {
        Submit(request.search());
        reply.set_event(event_);
    } else if (request.has_apply()) {
        Submit(request.apply().product(), &request.apply().values());
        reply.set_event(event_);
    } else if (request.has_iterate()) {
        const auto &initial = request.iterate().initial();
        Submit(initial.product(), &initial.values(), request.iterate().steps());
        reply.set_event(event_);
    } else if (request.has_download()) {
        Download(request.download().buffer(), reply);
    } else {
        throw std::invalid_argument("missing or unsupported compute operation");
    }
    return std::nullopt;
}

} // namespace drex::compute
