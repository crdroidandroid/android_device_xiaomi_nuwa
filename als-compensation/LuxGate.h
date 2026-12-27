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

    // Called before every raw sensor event reaches the library. Returns the
    // stamp of the sample the library last calculated lux from, or -1.
    int64_t beforeSensorEvent();
    // The same, read from the library's thread while it calculates.
    int64_t calculation() const;
    // Called with every lux the library is about to send.
    bool shouldSend(int32_t type, float lux);
    // Holds back a lux value regardless of the panel share; returns whether
    // there is a reported value to keep.
    bool hold(int32_t type, float lux);
    // Whether a report of this type and value is the lux the gate handles.
    bool isLuxReport(int32_t type, float lux);
    // Clear counts a full white screen adds at the highest recent backlight.
    double maxPanelClear();
    // Called when the hub took a value.
    void sent(float lux);
    // The panel turned on: the library sends its next value without comparing
    // it, and so does the gate.
    void reset();

  private:
    using Table = std::vector<std::pair<double, double>>;  // backlight, clear counts

    void recordShare(double now);
    double maxShare(double now) const;
    bool eligible(int32_t type, float lux) const;
    static double now();
    double predictedLeak(const double* input) const;
    static double interpolate(const Table& table, double level);
    // A value past the band, above or below the reported one, at time
    void observePending(double time, bool above);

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
    int64_t mLastShareStamp = -1;
    std::array<Sample, 64> mShares{};
    size_t mNextShare = 0;
    struct Level {
        double time;
        double backlight;
    };
    std::array<Level, 8> mBacklights{};  // by second
    float mLastLux = -1.0f;
    float mReported = -1.0f;
    double mPendingTime = -1;
    double mLastPendingTime = -1;
    bool mPendingAbove = false;
    int mPendingCount = 0;
    bool mPendingSparse = false;  // values came further apart than kConfirmGapSeconds
    bool mHolding = false;
};

}  // namespace als
