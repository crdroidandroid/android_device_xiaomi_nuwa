/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <binder/IBinder.h>
#include <utils/StrongPointer.h>

#include <optional>

namespace als {

// The panel calibration enables an IGC dither that lifts pure black pixels to
// 1-8 of 1023. The stock display HAL drops it while the always-on display is
// shown; without that HAL, ask the color module directly.
class AodDither {
  public:
    // powerMode: MI_DISP_POWER_* from the display power event
    void onPowerMode(int powerMode);

  private:
    bool send(bool override);

    android::sp<android::IBinder> mService;
    // Last state the color module accepted; empty until known, so that a restart
    // of this process cannot leave a stale override in place
    std::optional<bool> mOverridden;
};

}  // namespace als
