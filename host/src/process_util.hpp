#pragma once

#include <windows.h>

#include <string>
#include <string_view>

namespace twinscreen {

struct ProcessResult {
    bool started = false;
    bool timed_out = false;
    DWORD exit_code = static_cast<DWORD>(-1);
    std::string output; // stdout + stderr
    [[nodiscard]] bool ok() const { return started && !timed_out && exit_code == 0; }
};

// Runs a console program hidden (no window) and captures its output. Only the output pipe is
// inherited, and the wait ends when the process exits even if a grandchild (e.g. the adb server)
// keeps the pipe open.
// `input` (small, up to a few KB) is written to the child's stdin: use it for secrets, so they never
// show up in a command line.
ProcessResult run_process(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms = 15000,
                          std::string_view input = {});

// Starts a program hidden and detached, without waiting (stdio to NUL).
bool spawn_detached(const std::wstring& exe, const std::wstring& args);

std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& s);

} // namespace twinscreen
