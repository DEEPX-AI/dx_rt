/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once

#include "dxrt/common.h"

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#ifdef __linux__
    #include <unistd.h>
#endif
#include <errno.h>
#include <string.h>
#ifdef __linux__
    #include <sys/mman.h>
    #include <sys/ioctl.h>
#endif
#include <sys/types.h>
#include <limits>
#include <algorithm>
#include <iostream>
#include <sstream>
#include <iomanip>
#include <unordered_map>
#include <string>
#include <memory>
#include <mutex>
#include <atomic>
#include <thread>
#include <vector>
#include <chrono>
#include <array>
#include <condition_variable>
#include <utility>
#include <set>
#include <tuple>

#include "dxrt/request.h"
#include "dxrt/driver.h"
#include "dxrt/device_struct.h"
#include "dxrt/worker.h"
#include "dxrt/driver_adapter/driver_adapter.h"
#include "dxrt/util.h"
#include "dxrt/device.h"
#include "dxrt/memory.h"
#include "dxrt/task.h"
#include "dxrt/buffer.h"
#include "dxrt/profiler.h"
#include "dxrt/filesys_support.h"
#include "dxrt/device_version.h"
#include "service_error.h"
#include "dxrt/fw.h"
#include "dxrt/multiprocess_memory.h"
#include "dxrt/driver_adapter/linux_driver_adapter.h"
#include "dxrt/usage_timer.h"
#include "dxrt/driver.h"
#include "dxrt/device_core.h"
#include "../device_pool/device_dispatcher.h"
#include "bound_manager.h"
#include "dxrt/handler_que_template.h"

#ifdef __linux__
    #include <poll.h>
#elif _WIN32
    #include <windows.h>

#endif

namespace dxrt {

DXRT_API std::ostream& operator<<(std::ostream& os, dxrt_sche_sub_cmd_t subCmd);

class Worker;
class Memory;
class InferenceOption;
class TaskData;
class Profiler;
class Buffer;
class FwLog;
class DXRT_API ServiceDevice  // NOSONAR:S1820
{
 public:
    // Type alias kept for API compatibility.  Implementation lives in DeviceDispatcher.
    using RecoveryAdapter = DeviceDispatcher::IRecoveryAdapter;

    explicit ServiceDevice(const std::string &);
    virtual ~ServiceDevice(void);
    ServiceDevice(const ServiceDevice&) = delete;
    ServiceDevice& operator=(const ServiceDevice&) = delete;
    ServiceDevice(ServiceDevice&&) = delete;
    ServiceDevice& operator=(ServiceDevice&&) = delete;

    std::string name() const { return _name; }
    int id() const { return _id; }

    dxrt_device_info_t info() const{ return _info;}
    dxrt_dev_info_t devInfo() const { return _devInfo; }
    dxrt_device_status_t status();
    int Process(dxrt_cmd_t, void*, uint32_t size = 0, uint32_t sub_cmd = 0) const;


    virtual int InferenceRequest(dxrt_request_acc_t* req);

    void Identify(int id_, uint32_t subCmd = 0);
    void SetSubMode(uint32_t cmd) { _subCmd = cmd; }
    void Terminate() const;

    int  AddBound(npu_bound_op boundOp);
    int  DeleteBound(npu_bound_op boundOp);
    int  GetBoundCount(npu_bound_op boundOp);
    int  GetBoundTypeCount();
    bool CanAcceptBound(npu_bound_op boundOp);

    void DMAReadAsync(const dxrt_meminfo_t& memInfo, pid_t pid, int seqId);
    void DMAWriteAsync(const dxrt_meminfo_t& memInfo, pid_t pid, int seqId);
    // Synchronous host-to-device write on the caller's thread (no completion callback).
    int WriteSync(const dxrt_meminfo_t& memInfo);
    void SetDMACompletionCallback(const std::function<void(bool, pid_t, int, int, int)> &callback);

    // Drops the cached DMA registrations that fall inside [base, base + size).
    // Must succeed before that host memory is unmapped: a registration the driver
    // refused to drop stays pinned to the old pages, and once the address is mapped
    // again every transfer matching it fails. Returns false if the driver still holds
    // any of them; those stay cached so a later call can retry.
    bool UnregisterDmaRange(const void* base, uint64_t size);


    void CallBack();


    //void Identify(int id_, dxrt::SkipMode skip);
    void SetCallback(const std::function<void(const dxrt_response_t&)>& f);
    void SetErrorCallback(const std::function<void(dxrt::dxrt_server_err_t, uint32_t, int, const dx_pcie_dev_err_t *)>& f);
    void SetRecoveryCallback(const std::function<void(dxrt::dxrt_server_err_t, uint32_t, int)>& f);
    void SetThrottleCallback(const std::function<void(dx_pcie_dev_ntfy_throt_t, int)>& f);
    void SetRecoveryAdapter(const std::shared_ptr<RecoveryAdapter>& adapter);
    void SetRmapRestoreCallback(const DeviceDispatcher::RmapRestoreCallback& f);

    static std::vector<shared_ptr<ServiceDevice>> CheckServiceDevices(uint32_t subCmd = 0);
    // A retired device stays blocked even if the Windows removal paths unblock it.
    bool isBlocked () const {return _isBlocked || _retired;}
    // A fault retired this device (SR-941). dxrtd keeps serving the other
    // devices; only a dxrtd restart clears it. Set by the dispatcher.
    void markRetired() { _retired = true; }
    bool isRetired() const { return _retired; }
#ifdef _WIN32
    void block() { _isBlocked = true; }
    void unblock() { _isBlocked = false; }
    // Blocks the device; returns true only if this call changed it from unblocked.
    bool blockIfUnblocked() { return !_isBlocked.exchange(true); }
    // While a removal is accepted, client DMA is failed instead of reaching the device.
    void setRemoving(bool removing) { _removing = removing; }
    // Device removal: the handler is kept across Identify; ReopenDevice reopens and re-identifies.
    void SetRemovalHandler(const DeviceRemovalHandler& handler);
    bool ReopenDevice();
#endif
    DeviceDispatcher* dispatcher() const { return _dispatcher.get(); }

    double getUsage(int core_id);

    void usageTimerTick();
    void DoCustomCommand(void *data, uint32_t subCmd, uint32_t size) const;
    void LoadPPCPUFirmware(uint64_t offset);

 private:
    int _id = 0;
    DeviceType _type = DeviceType::ACC_TYPE; /* 0: ACC type, 1: STD type */

    uint32_t _variant;
    int _devFd = -1;
#ifdef __linux__
    struct pollfd _devPollFd;
#elif _WIN32
    HANDLE _devHandle = INVALID_HANDLE_VALUE;
#endif
    std::string _file;
    std::string _name;
    dxrt_device_info_t _info;
    dxrt_dev_info_t _devInfo = {};
    dxrt_device_status_t _status;
    uint32_t _subCmd;
    int _load = 0;
    int _inferenceCnt = 0;
    bool _hasWorkers = false;
    Profiler &_profiler;

    std::unique_ptr<DeviceDispatcher> _dispatcher;
    std::unique_ptr<BoundManager>     _boundManager;

    std::mutex _lock;
    std::atomic<bool> _stop {false};


    std::shared_ptr<DeviceCore> _core;

    std::function<void(const dxrt_response_t&)> _callBack;

    std::function<void(dxrt::dxrt_server_err_t, uint32_t, int, const dx_pcie_dev_err_t *)> _errCallBack;
    std::function<void(dxrt::dxrt_server_err_t, uint32_t, int)> _recoveryCallBack;
    std::function<void(dx_pcie_dev_ntfy_throt_t, int)> _throttleCallBack;
    DeviceDispatcher::RmapRestoreCallback _rmapRestoreCallBack;
#ifdef _WIN32
    DeviceRemovalHandler _removalHandler;
    std::atomic<bool> _removing{false};
#endif
    std::atomic<bool> _isBlocked{false};
    // Kept in ServiceDevice, not the dispatcher: Identify() recreates the dispatcher.
    std::atomic<bool> _retired{false};
    std::array<UsageTimer, 3> _timer;

    struct DMAItem
    {
        dxrt_meminfo_t memInfo;
        pid_t pid;
        int seqId;
    };

    HandlerQueueThread<DMAItem> _readHandlerQueue;
    HandlerQueueThread<DMAItem> _writeHandlerQueue;
    std::function<void(bool, pid_t, int, int, int)> _dmaCompletionCallback;
    void HandleDMARead(const DMAItem& item, int ch);
    void HandleDMAWrite(const DMAItem& item, int ch);

    // Lazily pins each (host address, size, direction) the first time it is DMA'd so
    // repeated transfers on the same shared-memory slice skip per-transfer pin/map/unmap.
    // Best effort: a rejection disables registration for this device, except -EEXIST
    // for a stale registration at the address, which is dropped and registered anew.
    void EnsureDmaRegistered(const dxrt_meminfo_t& memInfo, bool input);
    using DmaRegKey = std::tuple<uint64_t, uint64_t, bool>;  // addr, size, input
    std::mutex _dmaRegLock;
    std::set<DmaRegKey> _dmaRegistered;
    bool _dmaRegDisabled = false;  // guarded by _dmaRegLock



    int UsageTimerTick();

};

}  // namespace dxrt
