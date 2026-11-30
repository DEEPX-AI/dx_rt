/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "dxrt/common.h"
#include "dxrt/driver.h"
#include "dxrt/device_core.h"
#include "dxrt/profiler.h"
#include "dxrt/usage_timer.h"
#include "service_error.h"
#include "dxrt/device_struct.h"

namespace dxrt {

DXRT_INTERNAL_API bool IsRecoverableDispatcherErrorForTest(uint32_t errCode);

// dxrtd ends itself after a device fault and relies on the service manager to restart it.
// On Windows abort() first runs Windows Error Reporting, which delayed the exit by 7 s or more.
[[noreturn]] inline void TerminateForServiceRestart()
{
#ifdef _WIN32
    std::quick_exit(EXIT_FAILURE);
#else
    std::abort();
#endif
}

// DeviceDispatcher
//   Owns the NPU response polling threads (one per DMA channel, fixed at 3)
//   and the event polling thread (one per device).  Both groups talk to the
//   same DriverAdapter (DeviceCore) via ioctl, so they are bundled here.
//
//   Usage:
//     auto d = std::make_unique<DeviceDispatcher>(driverAdapter, deviceId,
//                                                 timer, profiler);
//     d->SetResponseCallback(...);
//     d->SetErrorCallback(...);
//     d->SetRecoveryCallback(...);
//     d->SetThrottleCallback(...);
//     d->SetRecoveryAdapter(...);  // optional; wire before StartThreads()
//     d->StartThreads();          // launches 3 + 1 threads
//     ...
//     d->RequestStop(); d->Join();
class DeviceDispatcher
{
 public:
    static constexpr int kResponseChannels = 3;

    // Recovery coordination interface implemented by dxrtd. The dispatcher no
    // longer drives in-service recovery (a fault retires the device, see
    // RetireDevice); the adapter is kept wired for the upper layer.
    // The three methods map to the phases in the DMA abort recovery document:
    //   PauseForRecovery   — Step 1+2: set recovery flag, drain in-flight DMA.
    //   ResumeAfterRecovery — Step 4: reset state, resume normal operation.
    //   OnRecoveryFailed   — Fatal path when DXRT_CMD_RECOVERY ioctl fails.
    class IRecoveryAdapter
    {
     public:
        virtual ~IRecoveryAdapter() = default;
        virtual bool PauseForRecovery(uint32_t errCode, int deviceId) = 0;
        virtual void ResumeAfterRecovery(int deviceId) = 0;
        virtual void OnRecoveryFailed(int deviceId) = 0;
    };

    using ResponseCallback = std::function<void(const dxrt_response_t&)>;
    using ErrorCallback    = std::function<void(dxrt_server_err_t, uint32_t, int,
                                                const dx_pcie_dev_err_t*)>;
    using RecoveryCallback = std::function<void(dxrt_server_err_t, uint32_t, int)>;
    using ThrottleCallback = std::function<void(dx_pcie_dev_ntfy_throt_t, int)>;
    using MemoryStatsProvider = std::function<bool(uint64_t* total, uint64_t* used, uint64_t* free)>;
    // Writes every model RMAP held for the device back to device memory
    // (FW DXRT_RECOV_RMAP). Returns the number of blocks written, or < 0.
    using RmapRestoreCallback = std::function<int(int deviceId)>;
    // Called once when a fault retires this device. dxrtd keeps running for the
    // other devices; only a dxrtd restart brings this device back.
    using RetiredCallback = std::function<void(int deviceId)>;

    DeviceDispatcher(std::shared_ptr<DeviceCore> core,
                     std::array<UsageTimer, kResponseChannels>& timer,
                     Profiler& profiler);
    ~DeviceDispatcher();

    DeviceDispatcher(const DeviceDispatcher&)            = delete;
    DeviceDispatcher& operator=(const DeviceDispatcher&) = delete;
    DeviceDispatcher(DeviceDispatcher&&)                 = delete;
    DeviceDispatcher& operator=(DeviceDispatcher&&)      = delete;

    // Callback registration.  All callbacks must be set before StartThreads();
    // they are read without locking from the worker threads.
    void SetResponseCallback(ResponseCallback cb) { _onResponse = std::move(cb); }
    void SetErrorCallback(ErrorCallback cb)       { _onError    = std::move(cb); }
    void SetRecoveryCallback(RecoveryCallback cb) { _onRecovery = std::move(cb); }
    void SetThrottleCallback(ThrottleCallback cb) { _onThrottle = std::move(cb); }
    void SetRmapRestoreCallback(RmapRestoreCallback cb) { _onRmapRestore = std::move(cb); }
    void SetRetiredCallback(RetiredCallback cb)   { _onRetired  = std::move(cb); }

    // Optional recovery adapter.  Must be set before StartThreads().
    void SetRecoveryAdapter(std::shared_ptr<IRecoveryAdapter> adapter)
    {
        _recoveryAdapter = std::move(adapter);
    }

    // Launches kResponseChannels response threads + 1 event thread.
    void StartThreads();

    // Signal all worker threads to stop and join them.  Idempotent.
    // (Kept minimal for now — refinement deferred to caller.)
    void RequestStop() { _stop.store(true); }
    void Join();

    bool IsBlocked() const { return _isBlocked.load(); }
    // True once a fault has retired this device (see RetireDevice).
    bool IsRetired() const { return _retired.load(); }
    int GetDeviceId() const { return _deviceId; }

    void OnTimerTick();
    double GetUsage(int channel) const;
    dxrt_device_status_t GetStatus() const { return _core->Status(); }
    bool FillDeviceSpec(dxrt_device_info_t* spec, dxrt_dev_info_t* devInfo);
    void SetMemoryStatsProvider(MemoryStatsProvider provider);
    bool GetMemoryStats(uint64_t* total, uint64_t* used, uint64_t* free) const;

private:
    int  Process(dxrt_cmd_t cmd, void* data, uint32_t size = 0, uint32_t sub_cmd = 0) const;
    int  ResponseLoop(int channel);
    int  EventLoop();
    void LogDmaChannelStatus(const dx_pcie_dev_err_t* err, uint32_t err_code) const;
    void HandleFwRecoveryEvent(uint32_t action);

    // A device fault retires only this device: refuse new work (RetiredCallback),
    // tell its clients (ErrorCallback), and optionally reset the device so the
    // next dxrtd start finds it healthy. dxrtd keeps serving the other devices.
    // Only the first fault acts; later ones are logged and ignored.
    enum class RetireReset { None, Reset };
    void RetireDevice(dxrt_server_err_t err, uint32_t code, const dx_pcie_dev_err_t* errInfo,
                      RetireReset reset, const char* where);

    std::shared_ptr<DeviceCore>                   _core;
    int                                           _deviceId;
    std::array<UsageTimer, kResponseChannels>&    _timer;
    Profiler&                                     _profiler;

    std::array<std::thread, kResponseChannels>    _responseThreads;
    std::thread                                   _eventThread;

    std::atomic<bool>                             _stop{false};
    std::atomic<bool>                             _isBlocked{false};
    std::atomic<bool>                             _retired{false};

    ResponseCallback _onResponse;
    ErrorCallback    _onError;
    RecoveryCallback _onRecovery;
    ThrottleCallback _onThrottle;
    RmapRestoreCallback _onRmapRestore;
    RetiredCallback  _onRetired;

    std::shared_ptr<IRecoveryAdapter>             _recoveryAdapter;

    mutable std::mutex _memoryStatsMutex;
    MemoryStatsProvider _memoryStatsProvider;
};

}  // namespace dxrt
