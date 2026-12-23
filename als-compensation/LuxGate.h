/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <atomic>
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
    // The panel turned on: the library sends its next value without comparing
    // it, and so does the gate.
    void reset();

  private:
    using Table = std::vector<std::pair<double, double>>;  // backlight, clear counts

    void recordShare(double now);
    double maxShare(double now) const;
    static double now();
    double predictedLeak(const double* input) const;
    static double interpolate(const Table& table, double level);

    void* mAlgo = nullptr;
    std::array<Table, 3> mTables;  // full red, green and blue screens
    bool mTablesLoaded = false;
    std::atomic<bool> mReady = false;

    std::mutex mLock;
    struct Sample {
        double time;
        double share;
    };
    struct Inputs {
        double input[4];
        double channels[4];
    };
    Inputs mLastInputs{};
    std::array<Sample, 64> mShares{};
    size_t mNextShare = 0;
    float mLastLux = -1.0f;
    float mReported = -1.0f;
    double mPendingTime = -1;
    double mLastPendingTime = -1;
    bool mPendingAbove = false;
    bool mHolding = false;
};

}  // namespace als
