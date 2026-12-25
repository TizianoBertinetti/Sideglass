#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace twinscreen {

// Collects every line written to std::cout / std::cerr (from any thread) so the GUI can show it,
// and appends it to %LOCALAPPDATA%\TwinScreen\twinscreen.log.
class LogSink {
public:
    static LogSink& instance();

    // Redirects std::cout and std::cerr into the sink. `echo` keeps writing to the original
    // streams too (CLI mode with a console).
    // Cada modo escribe su archivo: la consola no puede pisar el registro de la ventana abierta.
    void install(bool echo, const char* file_name);

    void add(std::string line);
    // Lines added after `seq` (sequence numbers start at 1). Returns the newest sequence number.
    uint64_t copy_since(uint64_t seq, std::vector<std::string>& out) const;

private:
    LogSink() = default;
    mutable std::mutex mtx_;
    std::deque<std::string> lines_;
    uint64_t last_seq_ = 0;
    static constexpr size_t kMaxLines = 2000;
};

} // namespace twinscreen
