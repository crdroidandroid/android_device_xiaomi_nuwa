/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "als-compensation"

#include "AodDither.h"

#include <android-base/logging.h>
#include <binder/IServiceManager.h>
#include <binder/Parcel.h>
#include <display/drm/mi_disp.h>
#include <utils/String16.h>

namespace als {

namespace {

constexpr char kServiceName[] = "display.mistcservice";
constexpr char16_t kInterfaceDescriptor[] = u"android.display.IMiStcService";
// IMiStcService transaction: { int32 override, int32 display, int32 strength }.
// Without the override the strength from the calibration file applies.
constexpr uint32_t kSetIgcDither = 14;

}  // namespace

void AodDither::onPowerMode(int powerMode) {
    bool override;
    switch (powerMode) {
        case MI_DISP_POWER_LP1:
        case MI_DISP_POWER_LP2:
            override = true;
            break;
        case MI_DISP_POWER_ON:
            override = false;
            break;
        default:
            // Nothing visible; decide when the panel shows something again
            return;
    }
    if (mOverridden == override) {
        return;
    }
    // A restarted composer leaves a dead handle behind: look it up again once
    if (send(override) || send(override)) {
        mOverridden = override;
    } else {
        mOverridden.reset();
    }
}

bool AodDither::send(bool override) {
    if (mService == nullptr) {
        mService = android::defaultServiceManager()->checkService(
                android::String16(kServiceName));
        if (mService == nullptr) {
            LOG(WARNING) << kServiceName << " not available";
            return false;
        }
    }
    android::Parcel data;
    data.writeInterfaceToken(android::String16(kInterfaceDescriptor));
    data.writeInt32(override ? 1 : 0);
    data.writeInt32(MI_DISP_PRIMARY);
    data.writeInt32(0);
    // One way: the service triggers a screen refresh before it returns, and it
    // never touches the reply for this transaction
    android::status_t rc =
            mService->transact(kSetIgcDither, data, nullptr, android::IBinder::FLAG_ONEWAY);
    if (rc != android::OK) {
        LOG(ERROR) << "cannot set IGC dither: " << rc;
        mService = nullptr;
        return false;
    }
    return true;
}

}  // namespace als
