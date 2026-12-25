// Permisos y ajustes de Windows que duran lo que dura el objeto: COM, prioridad de hilo, QoS y pantalla prendida.
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <avrt.h>
#include <objbase.h>
#include <qos2.h>

namespace twinscreen {

class ComGuard {
public:
    ComGuard() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized_ = SUCCEEDED(hr);
    }
    ~ComGuard() {
        if (initialized_) {
            CoUninitialize();
        }
    }
    ComGuard(const ComGuard&) = delete;
    ComGuard& operator=(const ComGuard&) = delete;

private:
    bool initialized_ = false;
};

// Registers the calling thread with MMCSS ("Capture"/"Pro Audio" class scheduling) so capture and
// encode are not starved when the desktop is busy. Same idea as Sunshine's thread priorities.
class MmcssGuard {
public:
    explicit MmcssGuard(const wchar_t* task) {
        DWORD idx = 0;
        handle_ = AvSetMmThreadCharacteristicsW(task, &idx);
        if (handle_) AvSetMmThreadPriority(handle_, AVRT_PRIORITY_HIGH);
    }
    ~MmcssGuard() {
        if (handle_) AvRevertMmThreadCharacteristics(handle_);
    }
    MmcssGuard(const MmcssGuard&) = delete;
    MmcssGuard& operator=(const MmcssGuard&) = delete;

private:
    HANDLE handle_ = nullptr;
};

// While a tablet is connected, keep the displays on: when Windows blanks them for inactivity,
// Desktop Duplication stops delivering frames and the tablet freezes (Sunshine does the same).
class DisplayAwakeGuard {
public:
    DisplayAwakeGuard() { SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED); }
    ~DisplayAwakeGuard() { SetThreadExecutionState(ES_CONTINUOUS); }
    DisplayAwakeGuard(const DisplayAwakeGuard&) = delete;
    DisplayAwakeGuard& operator=(const DisplayAwakeGuard&) = delete;
};

// Marks the video socket as audio/video traffic for the router (qwave.dll is optional).
class QosFlowGuard {
public:
    QosFlowGuard() = default;
    ~QosFlowGuard() { reset(); }
    QosFlowGuard(const QosFlowGuard&) = delete;
    QosFlowGuard& operator=(const QosFlowGuard&) = delete;

    void attach(SOCKET sock, const sockaddr_in& dest) {
        reset();
        dll_ = LoadLibraryW(L"qwave.dll");
        if (!dll_) return;
        using CreateFn = BOOL(WINAPI*)(PQOS_VERSION, PHANDLE);
        using AddFn = BOOL(WINAPI*)(HANDLE, SOCKET, PSOCKADDR, QOS_TRAFFIC_TYPE, DWORD, PQOS_FLOWID);

        auto create_fn = reinterpret_cast<CreateFn>(GetProcAddress(dll_, "QOSCreateHandle"));
        auto add_fn = reinterpret_cast<AddFn>(GetProcAddress(dll_, "QOSAddSocketToFlow"));
        remove_fn_ = reinterpret_cast<void*>(GetProcAddress(dll_, "QOSRemoveSocketFromFlow"));
        close_fn_ = reinterpret_cast<void*>(GetProcAddress(dll_, "QOSCloseHandle"));
        if (!create_fn || !add_fn || !close_fn_) {
            reset();
            return;
        }
        QOS_VERSION ver{1, 0};
        if (!create_fn(&ver, &handle_)) {
            reset();
            return;
        }
        sock_ = sock;
        if (!add_fn(handle_, sock_, const_cast<SOCKADDR*>(reinterpret_cast<const SOCKADDR*>(&dest)),
                    QOSTrafficTypeAudioVideo, QOS_NON_ADAPTIVE_FLOW, &flow_id_)) {
            flow_id_ = 0;
        }
    }

    void reset() {
        if (handle_) {
            if (flow_id_ != 0 && remove_fn_ && sock_ != INVALID_SOCKET) {
                using RemoveFn = BOOL(WINAPI*)(HANDLE, SOCKET, QOS_FLOWID, DWORD);
                reinterpret_cast<RemoveFn>(remove_fn_)(handle_, sock_, flow_id_, 0);
            }
            if (close_fn_) {
                using CloseFn = BOOL(WINAPI*)(HANDLE);
                reinterpret_cast<CloseFn>(close_fn_)(handle_);
            }
            handle_ = nullptr;
        }
        flow_id_ = 0;
        sock_ = INVALID_SOCKET;
        remove_fn_ = nullptr;
        close_fn_ = nullptr;
        if (dll_) {
            FreeLibrary(dll_);
            dll_ = nullptr;
        }
    }

private:
    HMODULE dll_ = nullptr;
    HANDLE handle_ = nullptr;
    SOCKET sock_ = INVALID_SOCKET;
    QOS_FLOWID flow_id_ = 0;
    void* remove_fn_ = nullptr;
    void* close_fn_ = nullptr;
};

} // namespace twinscreen
