#include "log_sink.hpp"

#include "app_paths.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <fstream>
#include <iostream>
#include <streambuf>

namespace twinscreen {

namespace {

// Line-buffered streambuf shared by cout and cerr. Writes from several threads are serialised;
// each `<<` of a complete line (the usual pattern here) stays intact.
class SinkBuf : public std::streambuf {
public:
    SinkBuf(std::streambuf* echo, bool is_err) : echo_(echo), is_err_(is_err) {}

protected:
    int_type overflow(int_type ch) override {
        if (ch == traits_type::eof()) return traits_type::not_eof(ch);
        const char c = traits_type::to_char_type(ch);
        put(&c, 1);
        return ch;
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        put(s, static_cast<size_t>(n));
        return n;
    }
    int sync() override {
        if (echo_) echo_->pubsync();
        return 0;
    }

private:
    void put(const char* s, size_t n) {
        std::lock_guard lock(mtx_);
        if (echo_) echo_->sputn(s, static_cast<std::streamsize>(n));
        for (size_t i = 0; i < n; ++i) {
            if (s[i] == '\n') {
                LogSink::instance().add(is_err_ ? "! " + pending_ : pending_);
                pending_.clear();
            } else if (s[i] != '\r') {
                pending_.push_back(s[i]);
            }
        }
    }

    std::mutex mtx_;
    std::string pending_;
    std::streambuf* echo_;
    bool is_err_;
};

const char* g_file_name = "sideglass.log";

std::ofstream& log_file() {
    static std::ofstream f = [] {
        const auto path = app_data_dir() / g_file_name;
        keep_previous_log(path);
        return std::ofstream(path, std::ios::trunc);
    }();
    return f;
}

} // namespace

LogSink& LogSink::instance() {
    static LogSink sink;
    return sink;
}

void LogSink::install(bool echo, const char* file_name) {
    g_file_name = file_name;
    static SinkBuf out_buf(echo ? std::cout.rdbuf() : nullptr, false);
    static SinkBuf err_buf(echo ? std::cerr.rdbuf() : nullptr, true);
    std::cout.rdbuf(&out_buf);
    std::cerr.rdbuf(&err_buf);
}

void LogSink::add(std::string line) {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    std::string stamped = std::format("{:02}:{:02}:{:02} {}", tm.tm_hour, tm.tm_min, tm.tm_sec, line);
    std::lock_guard lock(mtx_);
    auto& f = log_file();
    if (f) {
        f << stamped << '\n';
        f.flush();
    }
    lines_.push_back(std::move(stamped));
    ++last_seq_;
    while (lines_.size() > kMaxLines) lines_.pop_front();
}

uint64_t LogSink::copy_since(uint64_t seq, std::vector<std::string>& out) const {
    std::lock_guard lock(mtx_);
    const uint64_t first_seq = last_seq_ - lines_.size() + 1;
    uint64_t from = std::max(seq + 1, first_seq);
    for (uint64_t s = from; s <= last_seq_; ++s) {
        out.push_back(lines_[static_cast<size_t>(s - first_seq)]);
    }
    return last_seq_;
}

} // namespace twinscreen
