/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <vector>

namespace als {

// Panel light reaching the sensor, from the captured frame and backlight.
// Each photodiode sees the panel through its own spread around its position
// on the die; the panel's response to a code depends on the backlight, and
// its output rises as the whole frame draws less current. Fitted to this unit
// with test patterns at eleven backlight levels.
class LeakModel {
  public:
    LeakModel();
    // A capture of the panel in RGB888 whose stock screen sums are sums. Without
    // the full frame only the stock sensor region is valid: its border stands
    // in for the surround and the load is guessed from it.
    void setFrame(const uint8_t* buffer, int pitch, int rows, bool full,
                  const std::array<double, 3>& sums);
    // C, R, G, B counts at backlight bl for the recent capture with the screen
    // sums sums; false without one, or with different ones.
    bool leak(double bl, const double* sums, std::array<double, 4>* out);
    void clear();

  private:
    static constexpr int kRoiX0 = 809, kRoiX1 = 915, kRoiY0 = 69, kRoiY1 = 175;
    static constexpr int kRoi = (kRoiX1 - kRoiX0) * (kRoiY1 - kRoiY0);

    // A pixel read from the frame and what it adds to each photodiode
    struct Sample {
        int32_t x, y;
        float weight[4];
    };

    std::vector<Sample> mSamples;       // whole frame, sparse away from the sensor
    std::vector<uint32_t> mLoadPixels;  // one jittered pixel per block, for the load
    std::vector<float> mRoiWeights;     // [kRoi][4]: everything folded onto the region

    // The library can still calculate with an older capture than the newest
    static constexpr size_t kHistory = 3;
    struct Image {
        bool valid = false;
        bool full = false;
        std::array<double, 3> sums = {};
        // Weight of each code per primary and photodiode, and the share of
        // the frame at each code per primary
        alignas(16) float near[3][256][4];
        float frame[3][256];
    };

    std::mutex mLock;
    std::array<Image, kHistory> mImages;
    size_t mNewest = 0;
};

}  // namespace als
