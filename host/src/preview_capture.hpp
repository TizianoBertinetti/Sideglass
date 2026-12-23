#pragma once

#include <windows.h>
#include <d3d11.h>

#include <memory>
#include <string>

namespace twinscreen {

// Live picture of one monitor for the window, captured with Windows.Graphics.Capture on the
// window's own D3D11 device: GPU only, independent of the Desktop Duplication + encoder device.
// Each frame is copied into a mipmapped texture so it can be drawn sharp at any size.
class MonitorPreview {
public:
    MonitorPreview();
    ~MonitorPreview();
    MonitorPreview(const MonitorPreview&) = delete;
    MonitorPreview& operator=(const MonitorPreview&) = delete;

    static bool supported();

    bool start(ID3D11Device* device, HMONITOR monitor, std::string& err);
    void stop();
    [[nodiscard]] bool running() const;
    [[nodiscard]] HMONITOR monitor() const;

    // Takes the newest captured frame, if any. Call on the UI thread once per drawn frame.
    bool update(ID3D11DeviceContext* ctx);

    // Signalled when a new picture is ready: only when something changed on the monitor.
    [[nodiscard]] HANDLE frame_event() const;

    // View of the mip level that best fits drawing the picture display_w pixels wide (nullptr
    // until the first frame arrives).
    [[nodiscard]] ID3D11ShaderResourceView* view_for_width(float display_w) const;
    [[nodiscard]] int width() const;
    [[nodiscard]] int height() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// HMONITOR of a display by its GDI name (e.g. "\\.\DISPLAY6"), or nullptr.
HMONITOR monitor_from_device_name(const std::string& device_name);

} // namespace twinscreen
