/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace als {

// Holds back lux values whose error, given how much of the raw reading comes
// from the panel itself, could explain the difference to the reported value.
class LuxGate {
  public:
    static LuxGate& instance();

    // Loads the per-unit panel leakage tables; without them every value passes.
    void init(void* algo);

    // Called before every raw sensor event reaches the library.
    void beforeSensorEvent();
    // Called with every lux the library is about to send.
    bool shouldSend(int32_t type, float lux);
    // Called when the hub took a value.
    void sent(float lux);
    // The panel turned on: the next value always passes.
    void reset();

  private:
    using Table = std::vector<std::pair<double, double>>;  // backlight, clear counts

    bool consistent(float lux, float reported, double now, double* share);
    double predictedLeak(const double* input) const;
    static double interpolate(const Table& table, double level);

    void* mAlgo = nullptr;
    std::array<Table, 3> mTables;  // full red, green and blue screens
    bool mTablesLoaded = false;

    std::mutex mLock;
    struct Sample {
        double time;
        double share;
    };
    std::array<Sample, 16> mShares{};
    size_t mNextShare = 0;
    float mLastLux = -1.0f;
    float mReported = -1.0f;
    double mPendingTime = -1;
    bool mRestore = false;
};

}  // namespace als
