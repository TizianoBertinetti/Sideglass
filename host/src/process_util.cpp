#include "process_util.hpp"

#include <algorithm>
#include <vector>

namespace twinscreen {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

namespace {

// CreateProcess that inherits exactly the given handles (nothing else of ours leaks into the child).
bool create_with_handles(const std::wstring& exe, const std::wstring& args, HANDLE in, HANDLE out,
                         PROCESS_INFORMATION& pi) {
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size)) return false;
    HANDLE handles[2] = {in, out};
    const DWORD count = (in == out) ? 1 : 2;
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, count * sizeof(HANDLE),
                                  nullptr, nullptr)) {
        DeleteProcThreadAttributeList(attrs);
        return false;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = out;
    si.lpAttributeList = attrs;

    // Not our folder: the adb server stays running and would keep it in use (nobody could move or replace it).
    wchar_t cwd[MAX_PATH]{};
    GetSystemDirectoryW(cwd, MAX_PATH);
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, cwd,
                                   &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    return ok != FALSE;
}

HANDLE open_nul(bool write) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    return CreateFileW(L"NUL", write ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                       OPEN_EXISTING, 0, nullptr);
}

} // namespace

ProcessResult run_process(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms,
                          std::string_view input) {
    ProcessResult r;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return r;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE in_rd = INVALID_HANDLE_VALUE;
    if (input.empty()) {
        in_rd = open_nul(false);
    } else {
        HANDLE in_wr = nullptr;
        // The pipe buffer holds the whole input, so writing before the child starts cannot block.
        if (CreatePipe(&in_rd, &in_wr, &sa, static_cast<DWORD>(input.size()) + 16)) {
            SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
            DWORD written = 0;
            WriteFile(in_wr, input.data(), static_cast<DWORD>(input.size()), &written, nullptr);
            CloseHandle(in_wr);
        } else {
            in_rd = INVALID_HANDLE_VALUE;
        }
    }
    if (in_rd == INVALID_HANDLE_VALUE) {
        CloseHandle(wr);
        CloseHandle(rd);
        return r;
    }

    PROCESS_INFORMATION pi{};
    const bool started = create_with_handles(exe, args, in_rd, wr, pi);
    CloseHandle(wr);
    CloseHandle(in_rd);
    if (!started) {
        CloseHandle(rd);
        return r;
    }
    r.started = true;

    auto drain = [&]() {
        DWORD avail = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char buf[4096];
            DWORD got = 0;
            if (!ReadFile(rd, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) || got == 0) break;
            r.output.append(buf, got);
        }
    };
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        drain();
        const DWORD w = WaitForSingleObject(pi.hProcess, 20);
        if (w == WAIT_OBJECT_0) break;
        if (GetTickCount64() > deadline) {
            r.timed_out = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
            break;
        }
    }
    drain();
    GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    return r;
}

bool spawn_detached(const std::wstring& exe, const std::wstring& args) {
    HANDLE nul_in = open_nul(false);
    HANDLE nul_out = open_nul(true);
    if (nul_in == INVALID_HANDLE_VALUE || nul_out == INVALID_HANDLE_VALUE) {
        if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (nul_out != INVALID_HANDLE_VALUE) CloseHandle(nul_out);
        return false;
    }
    PROCESS_INFORMATION pi{};
    const bool ok = create_with_handles(exe, args, nul_in, nul_out, pi);
    CloseHandle(nul_in);
    CloseHandle(nul_out);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    return ok;
}

} // namespace twinscreen
