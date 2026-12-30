#include "compute/operations.h"

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
namespace data = drex::compute::v1;

void Require(bool value) {
    if (!value) {
        throw std::runtime_error("unexpected operation result");
    }
}

data::ComputeResponse Invoke(drex::compute::Operations &operations, const data::ComputeRequest &request) {
    data::ComputeResponse reply;
    if (const auto ranking = operations.Execute(request, reply)) {
        ranking->WriteTo(reply);
    }
    return reply;
}

void TestOperations() {
    auto cpu = drex::compute::MakeBackend("cpu");
    drex::compute::Operations operations(*cpu);
    data::ComputeRequest request;
    auto invoke = [&]() { return Invoke(operations, request); };
    auto reject = [&]() {
        try {
            invoke();
        } catch (const std::invalid_argument &) {
            return;
        }
        throw std::runtime_error("invalid operation accepted");
    };

    reject();
    request.mutable_allocate()->set_elements(0);
    reject();
    request.mutable_allocate()->set_elements(512 * 512 + 1);
    reject();
    request.mutable_allocate()->set_elements(2);
    const auto a = invoke().buffer();
    const auto b = invoke().buffer();
    request.mutable_allocate()->set_elements(1);
    const auto c = invoke().buffer();

    request.mutable_download()->set_buffer(a);
    reject();
    request.mutable_download()->set_buffer(0);
    reject();
    request.mutable_download()->set_buffer(999);
    reject();

    auto *upload = request.mutable_upload();
    upload->set_buffer(a);
    upload->add_values(2.0F);
    reject();
    upload->add_values(3.0F);
    invoke();
    upload->set_buffer(b);
    invoke();

    auto *mm = request.mutable_matmul();
    mm->set_left(a);
    mm->set_right(b);
    mm->set_output(c);
    mm->set_rows(1);
    mm->set_inner(2);
    mm->set_columns(513);
    reject();
    mm->set_columns(1);
    mm->set_output(a);
    reject();
    mm->set_output(c);
    const auto event = invoke().event();
    reject();
    request.mutable_download()->set_buffer(c);
    reject();
    request.mutable_wait()->set_event(event + 1);
    reject();
    Require(operations.WaitingFor(event));
    Require(operations.RunSlice(32).count() > 0);
    Require(!operations.HasWork());
    request.mutable_wait()->set_event(event);
    invoke();
    reject();
    request.mutable_download()->set_buffer(c);
    Require(invoke().values(0) == 13.0F);

    auto *apply = request.mutable_apply();
    auto *product = apply->mutable_product();
    product->set_left(a);
    product->set_right(b);
    product->set_output(c);
    product->set_rows(1);
    product->set_columns(1);
    product->set_inner(2);
    apply->add_values(4.0F);
    reject();
    apply->add_values(std::numeric_limits<float>::infinity());
    reject();
    apply->set_values(1, 5.0F);
    product->set_left(b);
    reject();
    product->set_left(a);
    product->set_output(a);
    reject();
    product->set_output(c);
    const auto initial = *apply;
    auto *iteration = request.mutable_iterate();
    *iteration->mutable_initial() = initial;
    for (const auto steps : {0U, 2U, 129U}) {
        iteration->set_steps(steps);
        reject();
        Require(!operations.HasWork());
    }
    request.mutable_download()->set_buffer(a);
    Require(invoke().values(0) == 2.0F);
    request.mutable_download()->set_buffer(b);
    Require(invoke().values(0) == 2.0F);

    // Malformed plans must not overwrite any of the earlier inputs.
    auto *search = request.mutable_search();
    search->add_candidates(a);
    search->add_query_buffers(b);
    search->add_values(4);
    search->add_values(5);
    search->mutable_rank()->add_buffers(b);
    search->mutable_rank()->set_parts(1);
    search->mutable_rank()->set_count(1);
    reject();
    search->mutable_rank()->set_buffers(0, c);
    search->mutable_rank()->set_count(2);
    reject();
    search->mutable_rank()->set_count(1);
    search->set_values(0, std::numeric_limits<float>::quiet_NaN());
    reject();
    search->clear_values();
    reject();
    request.mutable_download()->set_buffer(b);
    Require(invoke().values(0) == 2.0F);

    auto *rank = request.mutable_top_k();
    rank->set_parts(1);
    rank->set_count(1);
    reject();
    rank->add_buffers(a);
    rank->add_buffers(b);
    rank->set_count(3);
    const auto ranked = invoke();
    Require(ranked.matches_size() == 3 && ranked.matches(0).index() == 1 &&
            ranked.matches(1).index() == 3 && ranked.matches(2).index() == 0);
    rank->set_count(2);
    rank->set_parts(2);
    const auto joined = invoke();
    Require(joined.matches(0).score() == 6.0F && joined.matches(1).score() == 4.0F);
    rank->set_count(3);
    reject();
    rank->set_count(1);
    rank->set_buffers(1, c);
    reject();
    rank->set_parts(0);
    reject();
    rank->set_parts(3);
    reject();
    rank->set_parts(1);
    rank->set_buffers(1, 999);
    reject();
    search = request.mutable_search();
    search->add_candidates(a);
    search->add_query_buffers(b);
    search->add_values(4);
    search->add_values(5);
    search->mutable_rank()->add_buffers(c);
    search->mutable_rank()->set_parts(1);
    search->mutable_rank()->set_count(1);
    const auto query = invoke().event();
    Require(operations.WaitingFor(query));
    Require(operations.RunSlice(32).count() > 0);
    request.mutable_wait()->set_event(query);
    const auto found = invoke();
    Require(found.matches_size() == 1 && found.matches(0).score() == 23.0F);

    request.mutable_allocate()->set_elements(2);
    const auto fresh = invoke().buffer();
    rank = request.mutable_top_k();
    rank->set_count(1);
    rank->set_parts(1);
    rank->add_buffers(fresh);
    reject();
    upload = request.mutable_upload();
    upload->set_buffer(fresh);
    upload->add_values(std::numeric_limits<float>::infinity());
    upload->add_values(1.0F);
    invoke();
    rank = request.mutable_top_k();
    rank->set_count(1);
    rank->set_parts(1);
    rank->add_buffers(fresh);
    reject();

    request.mutable_allocate()->set_elements(512 * 512);
    invoke();
    invoke();
    invoke();
    reject();
}

void TestBatchedSearch() {
    auto cpu = drex::compute::MakeBackend("cpu");
    drex::compute::Operations operations(*cpu);
    data::ComputeRequest request;
    auto invoke = [&]() { return Invoke(operations, request); };
    auto allocate = [&](unsigned size) {
        request.mutable_allocate()->set_elements(size);
        return invoke().buffer();
    };
    const auto bank = allocate(6);
    const auto queries = allocate(4);
    const auto scores = allocate(6);
    const auto short_scores = allocate(5);
    auto *upload = request.mutable_upload();
    upload->set_buffer(bank);
    for (float v : {1.0F, 0.0F, 0.0F, 1.0F, 1.0F, 1.0F}) {
        upload->add_values(v);
    }
    invoke();
    auto *search = request.mutable_search();
    search->add_candidates(bank);
    search->add_query_buffers(queries);
    for (float v : {2.0F, 3.0F, 4.0F, 1.0F}) {
        search->add_values(v);
    }
    auto *rank = search->mutable_rank();
    rank->set_parts(1);
    rank->set_count(2);
    rank->add_buffers(scores);
    auto reject = [&]() {
        try {
            invoke();
        } catch (const std::invalid_argument &) {
            Require(!operations.HasWork());
            return;
        }
        throw std::runtime_error("invalid search batch accepted");
    };
    for (auto count : {0U, 1U, 3U, 33U}) {
        search->set_query_count(count);
        reject();
    }
    search->set_query_count(2);
    rank->set_buffers(0, short_scores);
    reject();
    rank->set_buffers(0, scores);
    rank->set_count(4);
    reject();
    rank->set_count(2);
    const auto event = invoke().event();
    Require(operations.RunSlice(2).count() > 0);
    Require(operations.RunSlice(2).count() > 0);
    request.mutable_wait()->set_event(event);
    const auto reply = invoke();
    Require(reply.matches_size() == 4 && reply.metrics().slices() == 2);
    Require(reply.matches(0).index() == 2 && reply.matches(0).score() == 6);
    Require(reply.matches(1).index() == 1 && reply.matches(1).score() == 4);
    Require(reply.matches(2).index() == 2 && reply.matches(2).score() == 4);
    Require(reply.matches(3).index() == 0 && reply.matches(3).score() == 3);
}

void TestCpuTileBoundaries() {
    auto cpu = drex::compute::MakeBackend("cpu");
    constexpr unsigned first = 3;
    constexpr float sentinel = -9999.0F;
    for (unsigned columns : {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 12U, 15U, 16U, 17U, 24U, 31U, 32U, 33U, 65U, 257U, 511U, 512U}) {
        for (unsigned rows : {1U, 3U, 4U, 5U, 7U, 8U, 9U, 11U, 32U}) {
            const unsigned inner = rows == 4 || rows == 8 ? 512 : 29;
            const std::size_t total = first + rows + 1;
            std::vector<float> a(total * inner);
            std::vector<float> b(static_cast<std::size_t>(inner) * columns);
            std::vector<float> result(total * columns, sentinel);
            for (unsigned n = 0; n < a.size(); ++n) {
                a[n] = static_cast<float>(static_cast<int>(n * 37 % 17) - 8) / 33.0F;
            }
            for (unsigned n = 0; n < b.size(); ++n) {
                b[n] = static_cast<float>(static_cast<int>(n * 91 % 23) - 11) / 19.0F;
            }
            cpu->Matmul({a.data(), b.data(), result.data(), {rows, inner, columns}, first});
            for (unsigned i = 0; i < total; ++i) {
                for (unsigned j = 0; j < columns; ++j) {
                    const float value = result[i * columns + j];
                    if (i < first || i >= first + rows) {
                        Require(value == sentinel);
                        continue;
                    }
                    double dot = 0;
                    for (unsigned k = 0; k < inner; ++k) {
                        dot += static_cast<double>(a[i * inner + k]) * b[k * columns + j];
                    }
                    Require(std::abs(static_cast<double>(value) - dot) < 1e-5);
                }
            }
        }
    }
}

void TestRowSlices() {
    auto cpu = drex::compute::MakeBackend("cpu");
    drex::compute::Operations operations(*cpu);
    data::ComputeRequest request;
    auto invoke = [&]() { return Invoke(operations, request); };
    request.mutable_allocate()->set_elements(65 * 2);
    const auto left = invoke().buffer();
    request.mutable_allocate()->set_elements(2 * 3);
    const auto right = invoke().buffer();
    request.mutable_allocate()->set_elements(65 * 3);
    const auto out = invoke().buffer();
    auto *upload = request.mutable_upload();
    upload->set_buffer(left);
    for (int i = 0; i < 65; ++i) {
        upload->add_values(static_cast<float>(i));
        upload->add_values(1.0F);
    }
    invoke();
    upload->set_buffer(right);
    upload->clear_values();
    for (float value : {2.0F, -1.0F, 0.0F, 1.0F, 0.0F, 3.0F}) {
        upload->add_values(value);
    }
    invoke();
    auto *op = request.mutable_matmul();
    op->set_left(left);
    op->set_right(right);
    op->set_output(out);
    op->set_rows(65);
    op->set_inner(2);
    op->set_columns(3);
    const auto original = *op;
    const auto event = invoke().event();
    std::chrono::nanoseconds shared{};
    for (int i = 0; i < 3; ++i) {
        Require(operations.WaitingFor(event));
        const auto duration = operations.RunSlice(32, i != 1);
        Require(duration.count() > 0);
        if (i != 1) {
            shared += duration;
        }
    }
    Require(!operations.HasWork());
    request.mutable_wait()->set_event(event);
    const auto metrics = invoke().metrics();
    Require(metrics.slices() == 3 && metrics.compute_ns() > 0 && metrics.timer() == "host");
    Require(metrics.has_macs() && metrics.macs() == std::uint64_t{65} * 2 * 3);
    Require(metrics.has_contended_ns() && metrics.contended_ns() == static_cast<std::uint64_t>(shared.count()) &&
            metrics.contended_ns() < metrics.compute_ns());
    request.mutable_download()->set_buffer(out);
    const auto result = invoke();
    Require(result.values_size() == 65 * 3);
    for (int i = 0; i < 65; ++i) {
        Require(result.values(i * 3) == static_cast<float>(2 * i + 1));
        Require(result.values(i * 3 + 1) == static_cast<float>(-i));
        Require(result.values(i * 3 + 2) == 3.0F);
    }
    auto *apply = request.mutable_apply();
    *apply->mutable_product() = original;
    for (int i = 64; i >= 0; --i) {
        apply->add_values(static_cast<float>(i));
        apply->add_values(1.0F);
    }
    const auto fused = invoke().event();
    Require(operations.HasLocalWaiter());
    for (int turn = 0; turn < 3; ++turn) {
        Require(operations.WaitingFor(fused) && !operations.IsSearch());
        Require(operations.RunSlice(32).count() > 0);
    }
    request.mutable_wait()->set_event(fused);
    const auto transformed = invoke();
    Require(!operations.HasLocalWaiter());
    Require(transformed.metrics().has_contended_ns() && transformed.metrics().contended_ns() == 0);
    Require(transformed.metrics().macs() == std::uint64_t{65} * 2 * 3);
    Require(transformed.metrics().slices() == 3 && transformed.values_size() == 65 * 3);
    for (int row = 0; row < 65; ++row) {
        for (int col = 0; col < 3; ++col) {
            Require(transformed.values(row * 3 + col) == result.values((64 - row) * 3 + col));
        }
    }
}

void TestChainDispatches() {
    const auto check = [](std::uint32_t rows, std::uint32_t steps, std::uint32_t expected) {
        auto cpu = drex::compute::MakeBackend("cpu");
        drex::compute::Operations ops(*cpu);
        data::ComputeRequest request;
        const auto allocate = [&](std::uint32_t count) {
            request.mutable_allocate()->set_elements(count);
            return Invoke(ops, request).buffer();
        };
        const auto left = allocate(rows);
        const auto right = allocate(1);
        const auto output = allocate(rows);
        request.mutable_upload()->set_buffer(right);
        request.mutable_upload()->add_values(-1.0F);
        Invoke(ops, request);
        auto *chain = request.mutable_iterate();
        chain->set_steps(steps);
        auto *initial = chain->mutable_initial();
        auto *product = initial->mutable_product();
        product->set_left(left);
        product->set_right(right);
        product->set_output(output);
        product->set_rows(rows);
        product->set_inner(1);
        product->set_columns(1);
        for (std::uint32_t i = 0; i < rows; ++i) {
            initial->add_values(static_cast<float>(i + 1));
        }
        const auto event = Invoke(ops, request).event();
        while (ops.HasWork()) {
            Require(ops.SharedSliceRows(false) == 32);
            Require(ops.RunSlice(ops.SharedSliceRows(true)).count() > 0);
        }
        request.mutable_wait()->set_event(event);
        const auto reply = Invoke(ops, request);
        Require(reply.metrics().slices() == expected && reply.metrics().macs() == std::uint64_t{rows} * steps);
        Require(reply.values_size() == static_cast<int>(rows));
        for (int i = 0; i < reply.values_size(); ++i) {
            Require(reply.values(i) == static_cast<float>((steps % 2 == 0 ? 1 : -1) * (i + 1)));
        }
    };
    check(65, 3, 9);
    check(511, 3, 24);
    check(512, 3, 18);
    check(257, 8, 24);
    check(512, 15, 30);
    check(65, 16, 16);
    check(512, 128, 128);
}

void TestDetachedRanking() {
    data::ComputeResponse reply;
    const auto snapshot = [&]() {
        auto cpu = drex::compute::MakeBackend("cpu");
        drex::compute::Operations operations(*cpu);
        data::ComputeRequest request;
        request.mutable_allocate()->set_elements(3);
        const auto id = Invoke(operations, request).buffer();
        auto *upload = request.mutable_upload();
        upload->set_buffer(id);
        for (const auto value : {1.0F, 2.0F, 2.0F}) {
            upload->add_values(value);
        }
        Invoke(operations, request);
        auto *top = request.mutable_top_k();
        top->set_count(2);
        top->set_parts(1);
        top->add_buffers(id);
        return operations.Execute(request, reply);
    }();
    if (!snapshot) {
        throw std::runtime_error("expected detached scores");
    }
    Require(reply.matches_size() == 0);
    snapshot->WriteTo(reply);
    Require(reply.matches_size() == 2 && reply.matches(0).index() == 1 && reply.matches(1).index() == 2);
}

} // namespace

int main() {
    try {
        TestOperations();
        TestDetachedRanking();
        TestBatchedSearch();
        TestCpuTileBoundaries();
        TestRowSlices();
        TestChainDispatches();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
