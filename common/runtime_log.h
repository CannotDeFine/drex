#pragma once

#include <absl/log/globals.h>
#include <absl/log/log_sink.h>

#include <iosfwd>
#include <mutex>
#include <string>

namespace drex::logging {

// Serializes concurrent log entries to a borrowed output stream. Event fields
// are escaped/bounded before rendering; rich_output adds presentation ANSI only.
// The stream must outlive the sink; this is presentation, not a durable audit log.
class RuntimeLogSink final : public absl::LogSink {
  public:
    RuntimeLogSink(std::string component, std::ostream &output,
                   bool rich_output = false);

    void Send(const absl::LogEntry &entry) override;
    void Flush() override;

  private:
    std::string component_;
    std::ostream &output_;
    bool rich_output_{false};
    std::mutex mutex_;
};

// Installs the DReX log presentation for one process lifetime. Construct this
// after absl::InitializeLog() and keep it alive until the process exits.
class RuntimeLogSession {
  public:
    explicit RuntimeLogSession(std::string component);
    ~RuntimeLogSession();

    RuntimeLogSession(const RuntimeLogSession &) = delete;
    RuntimeLogSession &operator=(const RuntimeLogSession &) = delete;

  private:
    RuntimeLogSink sink_;
    absl::ScopedStderrThreshold stderr_threshold_;
};

} // namespace drex::logging
