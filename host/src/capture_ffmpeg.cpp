#include "capture_ffmpeg.hpp"
#include "h264_parser.hpp"

#include <windows.h>

#include <array>
#include <format>
#include <iostream>
#include <string>
#include <utility>

namespace twinscreen {

namespace {

class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE h) noexcept : handle_(h) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(UniqueHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] bool valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

    void reset(HANDLE h = nullptr) noexcept {
        if (valid()) {
            CloseHandle(handle_);
        }
        handle_ = h;
    }

private:
    HANDLE handle_ = nullptr;
};

std::wstring build_ffmpeg_cmdline(const CaptureOptions& opts) {
    std::string input_part;
    std::string filter_part;

    if (opts.test_pattern) {
        input_part = std::format(
            "-re -f lavfi -i \"testsrc2=size={}x{}:rate={}\"",
            opts.width, opts.height, opts.fps
        );
        filter_part = "-pix_fmt nv12";
    } else {
        input_part = std::format(
            "-f lavfi -i \"ddagrab=output_idx={}:framerate={}:draw_mouse=1\"",
            opts.display_index, opts.fps
        );
        if (opts.scale_output) {
            filter_part = std::format(
                "-vf \"hwdownload,format=bgra,scale={}:{}:flags=fast_bilinear,format=nv12\"",
                opts.width, opts.height
            );
        } else {
            filter_part = "-vf \"hwdownload,format=bgra,format=nv12\"";
        }
    }

    std::string encoder_part;
    if (opts.encoder == EncoderKind::Amf) {
        encoder_part = std::format(
            "-c:v h264_amf -usage ultralowlatency -quality speed -rc cbr -b:v {} -bf 0 -g {}",
            opts.bitrate, opts.fps
        );
    } else {
        encoder_part = std::format(
            "-c:v libx264 -preset ultrafast -tune zerolatency -b:v {} -maxrate {} -bufsize {} -bf 0 -g {}",
            opts.bitrate, opts.bitrate, opts.bitrate, opts.fps
        );
    }

    const std::string cmd = std::format(
        "ffmpeg -hide_banner -loglevel warning {} {} {} -bsf:v dump_extra=freq=keyframe -f h264 pipe:1",
        input_part, filter_part, encoder_part
    );

    std::cout << "[capture] Launching: " << cmd << "\n";

    const int needed = MultiByteToWideChar(CP_UTF8, 0, cmd.c_str(), -1, nullptr, 0);
    std::wstring wcmd(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, cmd.c_str(), -1, wcmd.data(), needed);
    return wcmd;
}

} // namespace

bool stream_capture_h264(
    const CaptureOptions& opts,
    std::stop_token st,
    std::function<bool(std::span<const uint8_t>)> on_nal
) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE raw_read = nullptr;
    HANDLE raw_write = nullptr;
    if (!CreatePipe(&raw_read, &raw_write, &sa, 512 * 1024)) {
        std::cerr << "[capture] CreatePipe failed\n";
        return false;
    }

    UniqueHandle pipe_read(raw_read);
    UniqueHandle pipe_write(raw_write);

    // Ensure read end of pipe is not inherited by FFmpeg
    SetHandleInformation(pipe_read.get(), HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(STARTUPINFOW);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = pipe_write.get();
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    std::wstring cmdline = build_ffmpeg_cmdline(opts);

    if (!CreateProcessW(
            nullptr,
            cmdline.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        std::cerr << std::format("[capture] CreateProcessW failed (err={})\n", GetLastError());
        return false;
    }

    UniqueHandle proc_handle(pi.hProcess);
    UniqueHandle thread_handle(pi.hThread);

    // Close write end in parent so ReadFile sees EOF when FFmpeg exits
    pipe_write.reset();

    H264NalSplitter splitter(std::move(on_nal));
    std::array<uint8_t, 65536> read_buf{};
    bool ok = true;

    while (!st.stop_requested()) {
        DWORD bytes_read = 0;
        const BOOL read_ok = ReadFile(
            pipe_read.get(),
            read_buf.data(),
            static_cast<DWORD>(read_buf.size()),
            &bytes_read,
            nullptr
        );

        if (!read_ok || bytes_read == 0) {
            break;
        }

        if (!splitter.feed(std::span<const uint8_t>(read_buf.data(), bytes_read))) {
            ok = false;
            break;
        }
    }

    // Terminate FFmpeg cleanly on stop/disconnect
    TerminateProcess(proc_handle.get(), 0);
    WaitForSingleObject(proc_handle.get(), 2000);
    return ok;
}

} // namespace twinscreen
