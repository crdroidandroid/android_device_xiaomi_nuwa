/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <atomic>
#include <cmath>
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
    bool shouldSend(int32_t type, float lux, bool uncertain);
    // The screen turned off or dozes: rises are no longer delayed.
    void screenOff();
    // Holds back a lux value regardless of the panel share; returns whether
    // there is a reported value to keep.
    bool hold(int32_t type, float lux);
    // Whether a report of this type and value is the lux the gate handles.
    bool isLuxReport(int32_t type, float lux);
    // Clear counts a full white screen adds at the highest recent backlight.
    double maxPanelClear();
    // Changes when the panel turns on
    uint32_t generation();
    // Called when the hub took a value that was checked in this generation.
    // Returns whether it is the lux the gate compares with from now on.
    bool sent(int32_t type, float lux, uint32_t generation);
    // Clear counts our own model predicts for the panel in the calculation in
    // progress, NaN when the library's prediction is used.
    void setOwnLeak(double clear);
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
    // Consecutive reports of a value on the same side of the reported one
    struct Evidence {
        int64_t since = -1;
        int64_t jump = -1;       // first value much further off than nearest
        int64_t last = -1;
        int64_t stamp = -1;      // calculation of the last report
        int64_t nextStamp = -1;  // first calculation seen after that one
        int count = 0;
        bool sparse = false;
        bool above = false;
        float nearest = 0;       // to the reported value
        float jumpNearest = 0;   // the same since jump

        void observe(int64_t calculation);
        void support(int64_t time, int64_t calculation, float lux, bool isAbove);
        bool due(int64_t time, int64_t duration, float lux);
    };
    // An otherwise sendable large rise during motion
    Evidence mRise;
    // Values far from the reported one, whatever the panel's share
    Evidence mLasting;
    // Settled values a little off the reported one while ambient light dominates
    Evidence mSteady;
    int64_t mLastingCertain = -1;  // since when our own prediction rules out the reported one
    std::atomic<double> mOwnLeak = NAN;
    bool mScreenOn = true;
    uint32_t mGeneration = 0;
    bool riseDue(int64_t time, float lux);
    bool lastingDue(int64_t time, float lux);
    bool steadyDue(int64_t time, float lux, double share);
    double maxAmbientLux(double error) const;
    double panelClear(double time) const;
    bool provenRise(double time, float lux) const;
    double mPendingTime = -1;
    double mLastPendingTime = -1;
    bool mPendingAbove = false;
    int mPendingCount = 0;
    bool mPendingSparse = false;  // values came further apart than kConfirmGapSeconds
    bool mHolding = false;
};

}  // namespace als
