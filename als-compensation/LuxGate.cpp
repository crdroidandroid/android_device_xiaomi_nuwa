/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "als-compensation"

#include "LuxGate.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <pthread.h>
#include <sstream>
#include <string>

#include <android-base/logging.h>
#include <json/json.h>
#include <utils/SystemClock.h>

namespace als {

namespace {

// Layout of the stock library, which is pinned by sha1 in proprietary-files.txt.
// alsAlgo::process() gets the backlight level and the linear screen R, G, B
// over the sensor at this offset, and the raw C, R, G, B channels at the next.
constexpr size_t kAlgoInputOffset = 0x448;
constexpr size_t kAlgoChannelsOffset = 0x4e8;
// Sensor type the library reports lux for, and the last lux it sent; it only
// sends again when the new value differs by 5%.
constexpr size_t kAlgoReportTypeOffset = 0x59c;
constexpr size_t kAlgoLastSentLuxOffset = 0x5a0;
// Stamp of the sample of the last calculation, written right before it runs
constexpr size_t kAlgoCalculationOffset = 0x160;
// Mutex the library holds while it fills the inputs and runs the model.
constexpr size_t kAlgoLockOffset = 0x230;

// Screen R, G, B the library computes for a full white screen.
constexpr std::array<double, 3> kWhiteInput = {127006377.83, 190933139.73, 104408060.56};

constexpr char kUnitCalibration[] = "/mnt/vendor/persist/sensors/lightSensorCali.json";
constexpr char kDefaultCalibration[] = "/odm/etc/sensors/config/lightSensorConfig.json";

// The leakage model of the library is off by up to about its own estimate when
// the content over the sensor is not uniform or changed during integration.
constexpr double kModelError = 1.0;
constexpr double kMaxShare = 0.95;
constexpr double kShareWindowSeconds = 1.2;
// Values are compared with this much lux added, so that the band still has a
// width when either of them is at or near zero.
constexpr double kLuxFloor = 1.0;
// A change measured while the panel dominates the reading has to last.
constexpr double kConfirmShare = 0.3;
constexpr double kConfirmSeconds = 0.5;
// Values the library sends further apart than this confirm less: between
// them it may have calculated values back in the band without sending them.
// Three such values confirm, and evidence older than kStaleSeconds is dropped.
constexpr double kConfirmGapSeconds = 1.2;
constexpr int kSparseConfirmations = 3;
constexpr double kStaleSeconds = 3.0;
// Covers the content capture the clear channel is compared with.
constexpr double kBacklightWindowSeconds = 6.0;

bool parseTables(const char* path, const char* group,
                 std::array<std::vector<std::pair<double, double>>, 3>* out) {
    std::ifstream file(path);
    if (!file) {
        return false;
    }
    Json::Value root;
    Json::CharReaderBuilder builder;
    std::string errors;
    if (!Json::parseFromStream(builder, file, &root, &errors)) {
        LOG(WARNING) << "cannot parse " << path << ": " << errors;
        return false;
    }
    const Json::Value& cali = root["Cct"][group];
    static constexpr const char* kKeys[] = {"data_r", "data_g", "data_b"};
    for (size_t i = 0; i < 3; i++) {
        const Json::Value& rows = cali[kKeys[i]];
        if (!rows.isArray()) {
            return false;
        }
        auto& table = (*out)[i];
        table.clear();
        for (const auto& row : rows) {
            if (!row.isString()) {
                return false;
            }
            std::istringstream fields(row.asString());
            double level, clear;
            char comma;
            if (!(fields >> level >> comma >> clear) || !std::isfinite(level) ||
                !std::isfinite(clear) || clear < 0) {
                return false;
            }
            if (!table.empty() && level <= table.back().first) {
                return false;
            }
            table.emplace_back(level, clear);
        }
        if (table.size() < 2 || table.back().first <= 0) {
            return false;
        }
    }
    return true;
}

}  // namespace

LuxGate& LuxGate::instance() {
    static LuxGate gate;
    return gate;
}

void LuxGate::init(void* algo) {
    std::lock_guard<std::mutex> lock(mLock);
    mAlgo = algo;
    if (parseTables(kUnitCalibration, "panel_Info_cali", &mTables)) {
        mTablesLoaded = true;
    } else if (parseTables(kDefaultCalibration, "panel_Info_cali_ori", &mTables)) {
        LOG(WARNING) << "no unit panel calibration, using the default tables";
        mTablesLoaded = true;
    } else {
        LOG(ERROR) << "no panel calibration tables, lux is not filtered";
    }
    // Sensor events can arrive before this returns.
    mReady.store(mTablesLoaded, std::memory_order_release);
}

double LuxGate::interpolate(const Table& table, double level) {
    if (level <= 0) {
        return 0;
    }
    if (level >= table.back().first) {
        return table.back().second * level / table.back().first;
    }
    auto upper = std::upper_bound(table.begin(), table.end(), level,
                                  [](double value, const auto& row) { return value < row.first; });
    if (upper == table.begin()) {
        return table.front().second * level / std::max(table.front().first, 1.0);
    }
    auto lower = upper - 1;
    return lower->second +
           (upper->second - lower->second) * (level - lower->first) / (upper->first - lower->first);
}

double LuxGate::predictedLeak(const double* input) const {
    double leak = 0;
    for (size_t i = 0; i < 3; i++) {
        leak += std::max(input[1 + i], 0.0) / kWhiteInput[i] * interpolate(mTables[i], input[0]);
    }
    return leak;
}

void LuxGate::recordShare(double now) {
    Inputs inputs;
    memcpy(inputs.input, static_cast<const char*>(mAlgo) + kAlgoInputOffset, sizeof(inputs.input));
    memcpy(inputs.channels, static_cast<const char*>(mAlgo) + kAlgoChannelsOffset,
           sizeof(inputs.channels));
    int64_t stamp;
    memcpy(&stamp, static_cast<const char*>(mAlgo) + kAlgoCalculationOffset, sizeof(stamp));
    // Only a sample the library has not seen before counts: it does not
    // process every sensor event, and drops them for a while after screen on.
    // A new calculation counts even when its inputs repeat.
    if (stamp != mLastShareStamp || memcmp(&inputs, &mLastInputs, sizeof(inputs)) != 0) {
        mLastInputs = inputs;
        mLastShareStamp = stamp;
        double share = kMaxShare;
        if (inputs.channels[0] > 0 && std::isfinite(inputs.channels[0])) {
            const double leak = predictedLeak(inputs.input);
            if (std::isfinite(leak)) {
                share = std::clamp(leak / inputs.channels[0], 0.0, kMaxShare);
            }
        }
        mShares[mNextShare] = {now, share};
        mNextShare = (mNextShare + 1) % mShares.size();
    }
    // The highest backlight seen in each second
    const double second = std::floor(now);
    Level& level = mBacklights[static_cast<size_t>(second) % mBacklights.size()];
    if (level.time != second) {
        level = {second, mLastInputs.input[0]};
    } else {
        level.backlight = std::max(level.backlight, mLastInputs.input[0]);
    }
}

double LuxGate::maxShare(double now) const {
    double largest = 0;
    bool recent = false;
    for (const auto& sample : mShares) {
        if (now - sample.time < kShareWindowSeconds) {
            largest = std::max(largest, sample.share);
            recent = true;
        }
    }
    // Without a new calculation the panel's share is still the last one known
    if (!recent) {
        const Sample& last = mShares[(mNextShare + mShares.size() - 1) % mShares.size()];
        return last.time > 0 ? last.share : 0;
    }
    return largest;
}

int64_t LuxGate::calculation() const {
    if (!mReady.load(std::memory_order_acquire)) {
        return -1;
    }
    double backlight;
    int64_t stamp;
    memcpy(&backlight, static_cast<const char*>(mAlgo) + kAlgoInputOffset, sizeof(backlight));
    memcpy(&stamp, static_cast<const char*>(mAlgo) + kAlgoCalculationOffset, sizeof(stamp));
    // Without backlight the library returns before its filters
    return backlight > 0 ? stamp : -1;
}

int64_t LuxGate::beforeSensorEvent() {
    if (!mReady.load(std::memory_order_acquire)) {
        return -1;
    }
    // Same order as the library's thread, which calls shouldSend() with it held.
    auto* algoLock = reinterpret_cast<pthread_mutex_t*>(static_cast<char*>(mAlgo) + kAlgoLockOffset);
    pthread_mutex_lock(algoLock);
    {
        std::lock_guard<std::mutex> lock(mLock);
        // Content and backlight change between the values the library sends,
        // so follow the panel's share of the reading on every sample.
        recordShare(now());
        // The library stores what it computed even when it was held back, so
        // make it compare against the reported value until a new one is sent.
        if (mHolding && mReported >= 0) {
            memcpy(static_cast<char*>(mAlgo) + kAlgoLastSentLuxOffset, &mReported,
                   sizeof(mReported));
        }
    }
    const int64_t stamp = calculation();
    pthread_mutex_unlock(algoLock);
    return stamp;
}

bool LuxGate::shouldSend(int32_t type, float lux) {
    std::lock_guard<std::mutex> lock(mLock);
    if (mAlgo == nullptr) {
        return true;
    }
    int32_t reportType;
    memcpy(&reportType, static_cast<char*>(mAlgo) + kAlgoReportTypeOffset, sizeof(reportType));
    if (type != reportType || !std::isfinite(lux) || lux < 0) {
        return true;
    }

    const float previous = mLastLux;
    mLastLux = lux;
    if (!mTablesLoaded) {
        return true;
    }
    const double time = now();
    recordShare(time);
    if (mReported < 0) {
        return true;
    }

    // Judge every value by the largest panel share seen recently: content may
    // change between the capture and the integration window.
    const double share = maxShare(time);
    const double band = 1 + kModelError * share / (1 - share);
    const double value = lux + kLuxFloor;
    const double reported = mReported + kLuxFloor;
    // The library smooths its output: after an error it walks back towards the
    // true value over a few seconds. Steps towards the reported value are that
    // recovery, not a change of the ambient light, unless a change is already
    // being confirmed and the value only wavers.
    const bool converging =
            previous >= 0 && std::fabs(lux - mReported) < std::fabs(previous - mReported) * 0.99f;
    bool hold;
    if (reported >= value / band && reported <= value * band) {
        hold = true;
        mPendingTime = -1;
    } else if (converging && mPendingTime < 0) {
        hold = true;
    } else if (share >= kConfirmShare) {
        observePending(time, lux > mReported);
        hold = time - mPendingTime < kConfirmSeconds ||
               (mPendingSparse && mPendingCount < kSparseConfirmations);
    } else {
        hold = false;
        mPendingTime = -1;
    }
    if (hold) {
        mHolding = true;
        return false;
    }
    return true;
}

void LuxGate::observePending(double time, bool above) {
    if (mPendingTime < 0 || above != mPendingAbove || time - mLastPendingTime > kStaleSeconds) {
        mPendingTime = time;
        mPendingAbove = above;
        mPendingCount = 0;
        mPendingSparse = false;
    } else if (time - mLastPendingTime > kConfirmGapSeconds) {
        mPendingSparse = true;
    }
    mPendingCount++;
    mLastPendingTime = time;
}

bool LuxGate::isLuxReport(int32_t type, float lux) {
    if (!mReady.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mLock);
    return eligible(type, lux);
}

bool LuxGate::eligible(int32_t type, float lux) const {
    if (mReported < 0 || !std::isfinite(lux) || lux < 0) {
        return false;
    }
    int32_t reportType;
    memcpy(&reportType, static_cast<char*>(mAlgo) + kAlgoReportTypeOffset, sizeof(reportType));
    return type == reportType;
}

bool LuxGate::hold(int32_t type, float lux) {
    // Only a ready gate restores the reported value into the library
    if (!mReady.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mLock);
    if (!eligible(type, lux)) {
        return false;
    }
    mHolding = true;
    mLastLux = lux;
    if (mTablesLoaded && mPendingTime >= 0) {
        // A held value back in the band, or past it the other way, contradicts
        // the change being confirmed
        const double time = now();
        recordShare(time);
        const double share = maxShare(time);
        const double band = 1 + kModelError * share / (1 - share);
        const double value = lux + kLuxFloor;
        const double reported = mReported + kLuxFloor;
        if ((reported >= value / band && reported <= value * band) ||
            (lux > mReported) != mPendingAbove) {
            mPendingTime = -1;
        } else {
            // Still past the band the same way: the change stays pending
            observePending(time, mPendingAbove);
        }
    }
    return true;
}

double LuxGate::maxPanelClear() {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mTablesLoaded) {
        return INFINITY;
    }
    const double time = now();
    double backlight = mLastInputs.input[0];
    if (mReady.load(std::memory_order_acquire)) {
        // The calculation being reported may already use a higher backlight
        double current;
        memcpy(&current, static_cast<const char*>(mAlgo) + kAlgoInputOffset, sizeof(current));
        if (std::isfinite(current)) {
            backlight = std::max(backlight, current);
        }
    }
    for (const auto& level : mBacklights) {
        if (time - level.time < kBacklightWindowSeconds + 1) {
            backlight = std::max(backlight, level.backlight);
        }
    }
    double clear = 0;
    for (const auto& table : mTables) {
        clear += interpolate(table, backlight);
    }
    return clear;
}

void LuxGate::reset() {
    std::lock_guard<std::mutex> lock(mLock);
    mShares = {};
    mLastInputs = {};
    mLastShareStamp = -1;
    mBacklights = {};
    mLastLux = -1.0f;
    mReported = -1.0f;
    mPendingTime = -1;
    mPendingCount = 0;
    mPendingSparse = false;
    mHolding = false;
}

void LuxGate::sent(float lux) {
    std::lock_guard<std::mutex> lock(mLock);
    mReported = lux;
    mHolding = false;
    mPendingTime = -1;
}

double LuxGate::now() {
    return static_cast<double>(android::elapsedRealtimeNano()) / 1e9;
}

}  // namespace als
