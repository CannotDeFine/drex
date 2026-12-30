#include "client/compute_interrupt.h"

#include "client/controller_client.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace drex::client {
namespace {

// An immutable, process-lifetime descriptor pair. Construct it on the
// main thread before installing the handler. Keeping the pair alive avoids
// descriptor reuse if another thread is still returning from the handler.
struct NoticePipe {
    NoticePipe() {
        int fds[2]{};
        if (pipe2(fds, O_CLOEXEC) != 0) {
            throw std::runtime_error("cannot open compute signal pipe");
        }
        input = fds[0];
        output = fds[1];
        if (fcntl(output, F_SETFL, O_NONBLOCK) != 0) {
            close(input);
            close(output);
            throw std::runtime_error("cannot configure compute signal pipe");
        }
    }
    int input;
    int output;
};

const NoticePipe &Notices() {
    static const NoticePipe pipe;
    return pipe;
}

void Notify(int number) {
    const int saved = errno;
    const auto notice = static_cast<unsigned char>(number);
    // If full, an earlier interrupt already woke the worker.
    while (write(Notices().output, &notice, sizeof(notice)) < 0 && errno == EINTR) {
    }
    errno = saved;
}

} // namespace

ComputeInterrupt::Handler::Handler(int number, Action handler) : number_(number) {
    (void)Notices();
    struct sigaction action {};
    sigemptyset(&action.sa_mask);
    action.sa_handler = handler;
    action.sa_flags = SA_RESTART;
    if (sigaction(number_, &action, &previous_) != 0) {
        throw std::runtime_error("cannot install compute signal handler");
    }
}

ComputeInterrupt::Handler::~Handler() {
    sigaction(number_, &previous_, nullptr);
}

ComputeInterrupt::ComputeInterrupt(std::string controller)
    : controller_(std::move(controller)), interrupt_(SIGINT, Notify), terminate_(SIGTERM, Notify),
      broken_pipe_(SIGPIPE, SIG_IGN), worker_(&ComputeInterrupt::Wait, this) {}

ComputeInterrupt::~ComputeInterrupt() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        done_ = true;
        changed_.notify_one();
    }
    Notify(0);
    worker_.join();
}

void ComputeInterrupt::Wait() {
    unsigned char received = 0;
    ssize_t bytes = 0;
    do {
        bytes = read(Notices().input, &received, sizeof(received));
    } while (bytes < 0 && errno == EINTR);
    if (bytes != 1 || received == 0) {
        return;
    }
    // This is an ordinary worker, not an async signal handler. Use a
    // separate RPC client; stdin, stdout or the original RPC may be stuck.
    {
        std::unique_lock<std::mutex> lock(mutex_);
        // SIGTERM can race a submission whose reply is still in flight.
        // Allow a short acknowledgement window, but never cancel a
        // guessed task ID. No wait when interrupted during initial input.
        if (submitting_) {
            changed_.wait_for(lock, std::chrono::milliseconds(150), [this] { return done_ || !task_.empty(); });
        }
        if (done_) {
            return;
        }
        if (!task_.empty()) {
            BrpcControllerClient client({controller_, 750, 0});
            if (client.ready()) {
                (void)client.CancelTask(task_);
            }
        }
    }
    std::_Exit(128 + received);
}

} // namespace drex::client
