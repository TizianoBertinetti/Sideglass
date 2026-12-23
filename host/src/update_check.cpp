#include "update_check.hpp"

#include "logic.hpp"
#include "version.hpp"

#include <windows.h>
#include <winhttp.h>

#include <memory>

namespace twinscreen {

std::optional<std::string> check_for_update() {
#ifdef SIDEGLASS_TEST_DOWNLOADS
    return "99.0.0";
#endif
    struct Close {
        void operator()(void* h) const { WinHttpCloseHandle(h); }
    };
    using Handle = std::unique_ptr<void, Close>;

    const Handle session(WinHttpOpen(L"SideGlass", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return std::nullopt;
    WinHttpSetTimeouts(session.get(), 3000, 3000, 3000, 3000);
    const Handle connection(WinHttpConnect(session.get(), L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection) return std::nullopt;
    const Handle request(WinHttpOpenRequest(connection.get(), L"GET", kReleasesApiPath, nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request || !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) {
        return std::nullopt;
    }
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) ||
        status != 200) {
        return std::nullopt;
    }
    std::string body;
    char buf[8192];
    DWORD got = 0;
    while (body.size() < 1024 * 1024 && WinHttpReadData(request.get(), buf, sizeof(buf), &got) && got > 0) {
        body.append(buf, got);
    }
    return newer_release(body, SIDEGLASS_VERSION);
}

} // namespace twinscreen
