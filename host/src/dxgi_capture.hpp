#pragma once

#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace twinscreen {

inline constexpr const char* kRotatedMonitor =
    "El monitor está girado: en Configuración > Pantalla de Windows, poné la orientación «Horizontal».";

class DxgiCapture {
public:
    static constexpr int kFrameSlots = 4;

    DxgiCapture() = default;
    ~DxgiCapture() = default;

    DxgiCapture(const DxgiCapture&) = delete;
    DxgiCapture& operator=(const DxgiCapture&) = delete;

    // Initializes D3D11 device + DXGI Desktop Duplication for the given DXGI output index.
    bool init(int output_index, std::string& error_out);

    // Acquires next desktop frame into an internal GPU BGRA texture and composites the Windows cursor.
    bool acquire_frame(uint32_t timeout_ms, bool& is_new_frame);

    [[nodiscard]] ID3D11Device* device() const noexcept { return device_.Get(); }
    [[nodiscard]] ID3D11DeviceContext* context() const noexcept { return context_.Get(); }
    [[nodiscard]] ID3D11Multithread* multithread() const noexcept { return multithread_.Get(); }
    [[nodiscard]] ID3D11Texture2D* frame_texture() const noexcept {
        return frame_tex_[front_idx_].Get();
    }
    [[nodiscard]] bool needs_reinit() const noexcept { return needs_reinit_; }
    [[nodiscard]] uint16_t width() const noexcept { return width_; }
    [[nodiscard]] uint16_t height() const noexcept { return height_; }

private:
    Microsoft::WRL::ComPtr<IDXGIAdapter1> find_output(int output_index, std::string& error_out);
    bool create_device(IDXGIAdapter1* adapter, std::string& error_out);
    bool create_textures(std::string& error_out);
    int pick_back_slot() const noexcept;
    void sync_raw();
    bool create_duplication(std::string& error_out);
    bool init_cursor_pipeline(std::string& error_out);
    void raise_gpu_priority();
    bool poll_cursor_changed();
    void upload_cursor_texture(HCURSOR cursor);
    void composite_cursor();

    Microsoft::WRL::ComPtr<IDXGIOutput1> output1_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> raw_desktop_tex_;          // Clean desktop without cursor
    Microsoft::WRL::ComPtr<ID3D11Texture2D> frame_tex_[kFrameSlots];   // Ring-buffered GPU textures
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> frame_rtv_[kFrameSlots];
    int front_idx_ = 0;

    // GPU cursor quad pipeline (replaces GDI GetDC/DrawIconEx)
    Microsoft::WRL::ComPtr<ID3D11VertexShader> cursor_vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> cursor_ps_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cursor_cb_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> cursor_sampler_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursor_blend_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursor_tex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursor_srv_;

    int32_t origin_x_ = 0;
    int32_t origin_y_ = 0;
    uint16_t width_ = 0;
    uint16_t height_ = 0;
    bool has_valid_frame_ = false;
    bool raw_dirty_ = false;
    bool needs_reinit_ = false;
    std::vector<uint8_t> meta_buf_;
    std::string gpu_priority_ = "normal";

    bool cursor_visible_ = false;
    int32_t cursor_x_ = 0;
    int32_t cursor_y_ = 0;
    HCURSOR cached_cursor_ = nullptr;
    int cached_hot_x_ = 0;
    int cached_hot_y_ = 0;
    int cursor_w_ = 0;
    int cursor_h_ = 0;
};

} // namespace twinscreen
