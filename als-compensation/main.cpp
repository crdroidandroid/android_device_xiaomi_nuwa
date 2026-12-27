/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "als-compensation"

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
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
#include <utils/SystemClock.h>

#include "AodDither.h"
#include "CaptureGate.h"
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
constexpr char kFrameBufferCallbackSymbol[] = "_ZN4algo19frameBufferCallbackEPhiiii";
constexpr char kProcessMsgSymbol[] =
        "_Z11process_msgPN6vendor6xiaomi6sensor16citsensorservice4V2_07oem_msgE";
constexpr char kSscCalApiLibrary[] = "libssccalapi@2.0.so";

// oem_msg as built by alsAlgo::process() to report lux to the sensor hub
// (the sensor type is at offset 0)
constexpr size_t kOemMsgCommandOffset = 0x4;
constexpr size_t kOemMsgLuxOffset = 0x14;
constexpr int32_t kOemCommandReportLux = 201;

// android::hardware::sensors::V1_0::Event: timestamp, sensor handle, sensor
// type, then the data; the light sensor the library uses sends raw C, R, G, B.
constexpr size_t kEventTimestampOffset = 0;
constexpr size_t kEventTypeOffset = 12;
constexpr size_t kEventDataOffset = 16;
constexpr int32_t kRawLightSensorType = 33171111;

using FetchServiceFn = void* (*)(const char* name);
using RequestFramebufferFn = void (*)(void* algo, int displayId);
using SensorDataCallbackFn = int (*)(void* algo, int handle, const void* event);
using ProcessMsgFn = int (*)(void* msg);
using FrameBufferCallbackFn = long (*)(void* algo, unsigned char* buffer, int originX, int originY,
                                       int pitch, int rows);

std::atomic<SensorDataCallbackFn> gSensorDataCallback;
std::atomic<ProcessMsgFn> gProcessMsg;
std::atomic<FrameBufferCallbackFn> gFrameBufferCallback;
// Wakes the frame trigger when a sample makes a capture due
int gCaptureWake = -1;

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
    auto frameBufferCallback =
            reinterpret_cast<FrameBufferCallbackFn>(dlsym(handle, kFrameBufferCallbackSymbol));
    if (processMsg == nullptr || sensorDataCallback == nullptr || frameBufferCallback == nullptr) {
        LOG(ERROR) << "missing sensor hub symbols";
        return false;
    }
    gProcessMsg = processMsg;
    gSensorDataCallback = sensorDataCallback;
    gFrameBufferCallback = frameBufferCallback;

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

        auto& gate = als::CaptureGate::instance();
        pollfd fds[] = {{mFd.get(), POLLIN, 0}, {gCaptureWake, POLLIN, 0}};
        for (;;) {
            int timeout = -1;
            if (const int64_t deadline = gate.nextDeadline(); deadline >= 0) {
                const int64_t wait = deadline - android::elapsedRealtimeNano();
                timeout = wait > 0 ? static_cast<int>((wait + 999999) / 1000000) : 0;
            }
            if (poll(fds, 2, timeout) < 0) {
                if (errno == EINTR) {
                    continue;
                }
                PLOG(FATAL) << "poll";
            }
            if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
                LOG(FATAL) << "display event or wakeup descriptor failed";
            }
            if (fds[1].revents & POLLIN) {
                uint64_t count;
                (void)TEMP_FAILURE_RETRY(read(gCaptureWake, &count, sizeof(count)));
            }
            if (fds[0].revents & POLLIN) {
                readEvents();
            }
            if (gate.takeRequest(android::elapsedRealtimeNano())) {
                requestSample();
            }
        }
    }

  private:
    void readEvents() {
        alignas(disp_event_resp) uint8_t buffer[1024];
        // Returns all queued events that fit
        ssize_t rc = TEMP_FAILURE_RETRY(read(mFd, buffer, sizeof(buffer)));
        if (rc < 0) {
            PLOG(FATAL) << "read " << kDispFeaturePath;
        }
        const size_t len = static_cast<size_t>(rc);
        size_t offset = 0;
        while (len - offset >= sizeof(disp_event)) {
            auto* event = reinterpret_cast<disp_event_resp*>(buffer + offset);
            if (event->base.length < sizeof(disp_event) || event->base.length > len - offset) {
                LOG(ERROR) << "malformed display event, length " << event->base.length;
                break;
            }
            handleEvent(*event);
            offset += event->base.length;
        }
    }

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
                als::CaptureGate::instance().setActive(powerMode == MI_DISP_POWER_ON);
                setFrameEvents(powerMode == MI_DISP_POWER_ON);
                mAodDither.onPowerMode(powerMode);
                break;
            }
            case MI_DISP_EVENT_FRAME_COMMIT:
                if (mFrameEvents) {
                    als::CaptureGate::instance().onCommit(android::elapsedRealtimeNano());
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
extern "C" __attribute__((visibility("default"))) long alsFrameBufferCallback(
        void* algo, unsigned char* buffer, int originX, int originY, int pitch,
        int rows) __asm__("_ZN4algo19frameBufferCallbackEPhiiii");

int alsSensorDataCallback(void* algo, int handle, const void* event) {
    // Before the gate: what the library calculated so far predates this sample
    als::CaptureGate::instance().onCalculation(als::LuxGate::instance().beforeSensorEvent());
    int32_t type;
    memcpy(&type, static_cast<const char*>(event) + kEventTypeOffset, sizeof(type));
    if (type == kRawLightSensorType) {
        int64_t timestamp;
        float channels[4];
        memcpy(&timestamp, static_cast<const char*>(event) + kEventTimestampOffset,
               sizeof(timestamp));
        memcpy(channels, static_cast<const char*>(event) + kEventDataOffset, sizeof(channels));
        if (als::CaptureGate::instance().onSample(timestamp, android::elapsedRealtimeNano(),
                                                  channels)) {
            const uint64_t one = 1;
            (void)TEMP_FAILURE_RETRY(write(gCaptureWake, &one, sizeof(one)));
        }
    }
    return gSensorDataCallback.load()(algo, handle, event);
}

long alsFrameBufferCallback(void* algo, unsigned char* buffer, int originX, int originY, int pitch,
                            int rows) {
    als::CaptureGate::instance().onCapture(android::elapsedRealtimeNano());
    long rc = gFrameBufferCallback.load()(algo, buffer, originX, originY, pitch, rows);
    // A commit may have waited for this capture
    const uint64_t one = 1;
    (void)TEMP_FAILURE_RETRY(write(gCaptureWake, &one, sizeof(one)));
    return rc;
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
    auto& capture = als::CaptureGate::instance();
    const int64_t now = android::elapsedRealtimeNano();
    bool held = false;
    capture.onCalculation(gate.calculation());
    if (gate.isLuxReport(type, lux)) {
        held = capture.unsettled(now, gate.maxPanelClear()) &&
               gate.hold(type, lux);
        if (capture.account(now, held)) {
            const uint64_t one = 1;
            (void)TEMP_FAILURE_RETRY(write(gCaptureWake, &one, sizeof(one)));
        }
    }
    if (held || !gate.shouldSend(type, lux)) {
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
    // Sensor events can arrive while the library loads
    gCaptureWake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (gCaptureWake < 0) {
        PLOG(FATAL) << "eventfd";
    }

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
