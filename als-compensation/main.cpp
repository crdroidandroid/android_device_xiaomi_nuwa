/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "als-compensation"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <display/drm/mi_disp.h>
#include <hidl/HidlTransportSupport.h>
#include <utils/RefBase.h>

#include "AodDither.h"
#include "LuxGate.h"

namespace {

constexpr char kImplPath[] = "/odm/lib64/hw/vendor.xiaomi.sensor.citsensorservice@2.0-impl.so";
constexpr char kDispFeaturePath[] = "/dev/mi_display/disp_feature";

// Layout of the stock library, which is pinned by sha1 in proprietary-files.txt.
// CitSensorService keeps its sp<algo> (the "Als" instance) here:
constexpr size_t kServiceAlgoOffset = 0x30;
// algo keeps its frameBufferManager pointer here. algo::requestFramebuffer(int)
// uses it without a null check, and it stays null when CWB init failed.
constexpr size_t kAlgoFrameBufferManagerOffset = 0x98;

// Library entry points this executable interposes; the library binds them
// through its PLT, so the definitions below take precedence.
constexpr char kSensorDataCallbackSymbol[] =
        "_ZN4algo18sensorDataCallbackEiRKN7android8hardware7sensors4V1_05EventE";
constexpr char kProcessMsgSymbol[] =
        "_Z11process_msgPN6vendor6xiaomi6sensor16citsensorservice4V2_07oem_msgE";
constexpr char kSscCalApiLibrary[] = "libssccalapi@2.0.so";

// oem_msg as built by alsAlgo::process() to report lux to the sensor hub
// (the sensor type is at offset 0)
constexpr size_t kOemMsgCommandOffset = 0x4;
constexpr size_t kOemMsgLuxOffset = 0x14;
constexpr int32_t kOemCommandReportLux = 201;

using FetchServiceFn = void* (*)(const char* name);
using RequestFramebufferFn = void (*)(void* algo, int displayId);
using SensorDataCallbackFn = int (*)(void* algo, int handle, const void* event);
using ProcessMsgFn = int (*)(void* msg);

std::atomic<SensorDataCallbackFn> gSensorDataCallback;
std::atomic<ProcessMsgFn> gProcessMsg;

struct Compensation {
    void* algo = nullptr;
    RequestFramebufferFn requestFramebuffer = nullptr;
};

template <typename T>
T fieldAt(void* object, size_t offset) {
    T value;
    memcpy(&value, static_cast<char*>(object) + offset, sizeof(value));
    return value;
}

bool loadCompensation(Compensation* out) {
    void* handle = dlopen(kImplPath, RTLD_NOW);
    if (handle == nullptr) {
        LOG(ERROR) << "dlopen " << kImplPath << ": " << dlerror();
        return false;
    }

    auto fetch = reinterpret_cast<FetchServiceFn>(dlsym(handle, "HIDL_FETCH_ICitSensorService"));
    // algo::requestFramebuffer(int): the call the stock display HAL triggers on new frames
    auto request = reinterpret_cast<RequestFramebufferFn>(
            dlsym(handle, "_ZN4algo18requestFramebufferEi"));
    if (fetch == nullptr || request == nullptr) {
        LOG(ERROR) << "missing symbols in " << kImplPath;
        return false;
    }

    // Resolve the originals of the interposed functions before the library runs
    void* sscCalApi = dlopen(kSscCalApiLibrary, RTLD_NOW | RTLD_NOLOAD);
    auto processMsg = sscCalApi ? reinterpret_cast<ProcessMsgFn>(dlsym(sscCalApi, kProcessMsgSymbol))
                                : nullptr;
    auto sensorDataCallback =
            reinterpret_cast<SensorDataCallbackFn>(dlsym(handle, kSensorDataCallbackSymbol));
    if (processMsg == nullptr || sensorDataCallback == nullptr) {
        LOG(ERROR) << "missing sensor hub symbols";
        return false;
    }
    gProcessMsg = processMsg;
    gSensorDataCallback = sensorDataCallback;

    // The library opens its configuration through a path relative to /
    if (chdir("/") != 0) {
        PLOG(ERROR) << "chdir /";
        return false;
    }

    void* service = fetch("default");
    if (service == nullptr) {
        LOG(ERROR) << "HIDL_FETCH_ICitSensorService returned null";
        return false;
    }

    // Hold a strong reference, as the stock passthrough service does through
    // sp<>. The object derives virtually from android::RefBase; the offset of
    // that base sits three slots before the vtable (Itanium C++ ABI).
    const intptr_t* vtable = *static_cast<intptr_t**>(service);
    auto* refBase = reinterpret_cast<android::RefBase*>(static_cast<char*>(service) + vtable[-3]);
    refBase->incStrong(service);

    out->algo = fieldAt<void*>(service, kServiceAlgoOffset);
    out->requestFramebuffer = request;
    if (out->algo == nullptr) {
        LOG(ERROR) << "light sensor algorithm not created (persist.vendor.debug.cwb.disable?)";
        return false;
    }
    als::LuxGate::instance().init(out->algo);
    return true;
}

class FrameTrigger {
  public:
    explicit FrameTrigger(const Compensation& compensation) : mCompensation(compensation) {}

    [[noreturn]] void run() {
        mFd.reset(open(kDispFeaturePath, O_RDWR | O_CLOEXEC));
        if (mFd < 0) {
            PLOG(FATAL) << "open " << kDispFeaturePath;
        }
        if (!setEvent(MI_DISP_EVENT_POWER, true)) {
            LOG(FATAL) << "cannot register for display power events";
        }
        // Started in late_start with the panel on; power events correct this
        setFrameEvents(true);

        alignas(disp_event_resp) uint8_t buffer[1024];
        for (;;) {
            // Blocks until events are queued, then returns all that fit
            ssize_t rc = TEMP_FAILURE_RETRY(read(mFd, buffer, sizeof(buffer)));
            if (rc < 0) {
                PLOG(FATAL) << "read " << kDispFeaturePath;
            }
            const size_t len = static_cast<size_t>(rc);
            size_t offset = 0;
            while (len - offset >= sizeof(disp_event)) {
                auto* event = reinterpret_cast<disp_event_resp*>(buffer + offset);
                if (event->base.length < sizeof(disp_event) ||
                    event->base.length > len - offset) {
                    LOG(ERROR) << "malformed display event, length " << event->base.length;
                    break;
                }
                handleEvent(*event);
                offset += event->base.length;
            }
        }
    }

  private:
    bool setEvent(uint32_t type, bool enable) {
        disp_event_req req = {};
        req.base.flag = 0;
        req.base.disp_id = MI_DISP_PRIMARY;
        req.type = type;
        int rc = ioctl(mFd, enable ? MI_DISP_IOCTL_REGISTER_EVENT : MI_DISP_IOCTL_DEREGISTER_EVENT,
                       &req);
        if (rc != 0) {
            PLOG(ERROR) << (enable ? "register" : "deregister") << " display event " << type;
            return false;
        }
        return true;
    }

    void setFrameEvents(bool enable) {
        if (enable == mFrameEvents) {
            return;
        }
        if (setEvent(MI_DISP_EVENT_FRAME_COMMIT, enable)) {
            mFrameEvents = enable;
        } else if (enable) {
            LOG(ERROR) << "kernel without MI_DISP_EVENT_FRAME_COMMIT: content is only sampled "
                          "when the screen turns on";
        }
    }

    void handleEvent(const disp_event_resp& event) {
        if (event.base.disp_id != MI_DISP_PRIMARY) {
            return;
        }
        size_t dataLength = event.base.length - sizeof(disp_event);
        switch (event.base.type) {
            case MI_DISP_EVENT_POWER: {
                if (dataLength < sizeof(int32_t)) {
                    return;
                }
                int32_t powerMode;
                memcpy(&powerMode, event.data, sizeof(powerMode));
                if (powerMode == MI_DISP_POWER_ON && !mFrameEvents) {
                    // Ambient light may have changed while the panel was off
                    als::LuxGate::instance().reset();
                }
                setFrameEvents(powerMode == MI_DISP_POWER_ON);
                mAodDither.onPowerMode(powerMode);
                break;
            }
            case MI_DISP_EVENT_FRAME_COMMIT:
                if (mFrameEvents) {
                    requestSample();
                }
                break;
            default:
                break;
        }
    }

    void requestSample() {
        if (fieldAt<void*>(mCompensation.algo, kAlgoFrameBufferManagerOffset) == nullptr) {
            if (!mWarnedNoCwb) {
                LOG(ERROR) << "CWB capture not initialised; content compensation unavailable";
                mWarnedNoCwb = true;
            }
            return;
        }
        // Samples only while the library is armed by raw sensor data; it ignores
        // requests within 250 ms of the screen turning on.
        mCompensation.requestFramebuffer(mCompensation.algo, MI_DISP_PRIMARY);
    }

    const Compensation mCompensation;
    als::AodDither mAodDither;
    android::base::unique_fd mFd;
    bool mFrameEvents = false;
    bool mWarnedNoCwb = false;
};

}  // namespace

extern "C" __attribute__((visibility("default"))) int alsSensorDataCallback(
        void* algo, int handle, const void* event) __asm__(
        "_ZN4algo18sensorDataCallbackEiRKN7android8hardware7sensors4V1_05EventE");
extern "C" __attribute__((visibility("default"))) int alsProcessMsg(void* msg) __asm__(
        "_Z11process_msgPN6vendor6xiaomi6sensor16citsensorservice4V2_07oem_msgE");

int alsSensorDataCallback(void* algo, int handle, const void* event) {
    als::LuxGate::instance().beforeSensorEvent();
    return gSensorDataCallback.load()(algo, handle, event);
}

int alsProcessMsg(void* msg) {
    int32_t command;
    memcpy(&command, static_cast<char*>(msg) + kOemMsgCommandOffset, sizeof(command));
    if (command != kOemCommandReportLux) {
        return gProcessMsg.load()(msg);
    }
    int32_t type;
    float lux;
    memcpy(&type, msg, sizeof(type));
    memcpy(&lux, static_cast<char*>(msg) + kOemMsgLuxOffset, sizeof(lux));
    auto& gate = als::LuxGate::instance();
    if (!gate.shouldSend(type, lux)) {
        // Nothing reaches the hub, which keeps reporting the previous value
        return 0;
    }
    int rc = gProcessMsg.load()(msg);
    if (rc == 0) {
        gate.sent(lux);
    }
    return rc;
}

int main() {
    // Same pool as the stock service: sensor events, CWB completions and
    // display callbacks arrive over hwbinder.
    android::hardware::configureRpcThreadpool(5, true /* callerWillJoin */);

    Compensation compensation;
    if (!loadCompensation(&compensation)) {
        // Without the library there is nothing to do; don't let init restart us in a loop
        LOG(ERROR) << "light sensor compensation unavailable";
        for (;;) pause();
    }

    std::thread([compensation] { FrameTrigger(compensation).run(); }).detach();

    android::hardware::joinRpcThreadpool();
    return EXIT_FAILURE;
}
