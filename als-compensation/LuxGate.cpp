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
constexpr double kRiseRatio = 2.0;
constexpr int64_t kRiseLimitNs = 1500000000;
// The library reports a changed value on every calculation. Reports further
// apart than this need three of them to count, and end after kStaleSeconds.
constexpr int64_t kEvidenceGapNs = 1200000000;
constexpr int64_t kEvidenceStaleNs = 3000000000;
// Several calculations can be reported at once
constexpr int64_t kEvidenceStepNs = 20000000;
// A value this far off for this long is a change that the band would hide, or
// the end of an error. Errors in motion lasted up to 2.4 s in tests.
constexpr double kLastingRiseRatio = 3.0;
constexpr double kLastingFallRatio = 1.5;
constexpr int64_t kLastingRiseNs = 5000000000;
constexpr int64_t kLastingFallNs = 3000000000;
// Our prediction of the panel light can be this much too high, but usually is
// within the smaller one. A fall between them, or one without our prediction,
// can be its error and has to last longer.
constexpr double kOwnLeakError = 0.15;
constexpr double kOwnLeakUsualError = 0.05;
constexpr int64_t kLastingFallUnknownNs = 10000000000;
// Lux per clear count of the ambient light: 0.0145 measured under LED light,
// more keeps a value longer.
constexpr double kLuxPerCount = 0.015;
// Light with much infrared gives fewer lux per count, and some values read
// above the usual ratio.
constexpr double kMinLuxPerCount = 0.005;
constexpr double kMaxLuxPerCount = 0.019;
// A full white screen read at most 1.08 times its calibrated counts.
constexpr double kPanelClearMargin = 1.5;
// While ambient light dominates, settled values this far off on one side for
// this long show an error of the reported one that the band would keep.
constexpr double kSteadyRatio = 1.08;
constexpr int64_t kSteadyNs = 3000000000;
constexpr float kSteadyMinLux = 10.0f;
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
    const int64_t stamp = calculation();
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
        mRise.observe(stamp);
        mLasting.observe(stamp);
        mSteady.observe(stamp);
    }
    pthread_mutex_unlock(algoLock);
    return stamp;
}

// The library reports nothing once its lux is back at the reported value. The
// newest calculation may not have reported yet, so only the one before it can
// tell.
void LuxGate::Evidence::observe(int64_t calculation) {
    if (since >= 0 && calculation > stamp) {
        if (nextStamp < 0) {
            nextStamp = calculation;
        } else if (calculation > nextStamp) {
            since = -1;
        }
    }
}

void LuxGate::Evidence::support(int64_t time, int64_t calculation, float lux, bool isAbove) {
    if (since >= 0 &&
        (isAbove != above || time - last > kEvidenceStaleNs ||
         (nextStamp >= 0 && calculation > nextStamp))) {
        since = -1;
    }
    if (since < 0) {
        since = time;
        jump = -1;
        count = 0;
        sparse = false;
        above = isAbove;
        nearest = lux;
    } else if (time - last > kEvidenceGapNs) {
        sparse = true;
    }
    if (count == 0 || time - last > kEvidenceStepNs) {
        count++;
    }
    last = time;
    stamp = calculation;
    nextStamp = -1;
    nearest = above ? std::min(nearest, lux) : std::max(nearest, lux);
}

// Whether lux can be sent after changes on this side lasted for duration. One
// much further off than what lasted is a new error or a new change, and has to
// last itself unless the value comes back. So does each further one.
bool LuxGate::Evidence::due(int64_t time, int64_t duration, float lux) {
    if (since < 0 || time - since < duration || (sparse && count < kSparseConfirmations)) {
        return false;
    }
    const auto supported = [&](float level) {
        return above ? lux + kLuxFloor <= kRiseRatio * (level + kLuxFloor)
                     : (lux + kLuxFloor) * kRiseRatio >= level + kLuxFloor;
    };
    if (supported(nearest)) {
        jump = -1;
        return true;
    }
    if (jump < 0 || !supported(jumpNearest)) {
        jump = time;
        jumpNearest = lux;
    }
    jumpNearest = above ? std::min(jumpNearest, lux) : std::max(jumpNearest, lux);
    return time - jump >= kRiseLimitNs;
}

// Follows an armed veto on every report, including those CaptureGate holds, and
// returns whether it is over.
bool LuxGate::riseDue(int64_t time, float lux) {
    if (mRise.since < 0) {
        return false;
    }
    if (lux + kLuxFloor <= kRiseRatio * (mReported + kLuxFloor)) {
        mRise.since = -1;
        return false;
    }
    const int64_t since = mRise.since;
    mRise.support(time, calculation(), lux, true);
    if (mRise.since != since) {
        // Out of date: shouldSend() arms it again if this value needs it
        mRise.since = -1;
        return false;
    }
    return mRise.due(time, kRiseLimitNs, lux);
}

// Whether lux was far from the reported value, on the same side, long enough
// to be sent whatever the panel's share.
bool LuxGate::lastingDue(int64_t time, float lux) {
    if (!mScreenOn) {
        return false;
    }
    const double value = lux + kLuxFloor;
    const double reported = mReported + kLuxFloor;
    const bool above = value > kLastingRiseRatio * reported;
    if (!above && (value * kLastingFallRatio >= reported ||
                   mReported <= maxAmbientLux(kOwnLeakUsualError))) {
        mLasting.since = -1;
        return false;
    }
    mLasting.support(time, calculation(), lux, above);
    // False without our own prediction
    const bool certain = mReported > maxAmbientLux(kOwnLeakError);
    if (!certain || mLasting.since == time) {
        mLastingCertain = certain ? time : -1;
    } else if (mLastingCertain < 0) {
        mLastingCertain = time;
    }
    int64_t duration = kLastingRiseNs;
    if (!above) {
        duration = certain && time - mLastingCertain >= kLastingFallNs ? kLastingFallNs
                                                                      : kLastingFallUnknownNs;
    }
    return mLasting.due(time, duration, lux);
}

// The most ambient light the last clear reading can contain if our own
// prediction of the panel light is too high by error, or NaN without one. The
// library may have subtracted more, so a lower value does not contradict a
// report up to this.
double LuxGate::maxAmbientLux(double error) const {
    const double clear = mLastInputs.channels[0];
    const double leak = mOwnLeak.load(std::memory_order_relaxed);
    if (!std::isfinite(clear) || clear < 0 || !std::isfinite(leak)) {
        return NAN;
    }
    return std::max(clear - leak * (1 - error), 0.0) * kLuxPerCount + kLuxFloor;
}

// Whether even a full white screen leaves too much of the clear reading for the
// reported value to be right, so that a rise needs no confirmation.
bool LuxGate::provenRise(double time, float lux) const {
    const double clear = mLastInputs.channels[0];
    if (!mScreenOn || lux <= mReported || !std::isfinite(clear) || lux > clear * kMaxLuxPerCount) {
        return false;
    }
    const double ambient = clear - kPanelClearMargin * panelClear(time);
    return ambient * kMinLuxPerCount > kRiseRatio * (mReported + kLuxFloor);
}

// Whether settled values stayed on one side of the reported one and close to
// each other while the panel is a small part of the reading.
bool LuxGate::steadyDue(int64_t time, float lux, double share) {
    const double value = lux + kLuxFloor;
    const double reported = mReported + kLuxFloor;
    const bool above = value > reported;
    if (!mScreenOn || share >= kConfirmShare || std::max(lux, mReported) < kSteadyMinLux ||
        (above ? value / reported : reported / value) < kSteadyRatio) {
        mSteady.since = -1;
        return false;
    }
    // One that does not fit the ones before starts over
    const double nearest = mSteady.nearest + kLuxFloor;
    if (std::max(value, nearest) >= kSteadyRatio * std::min(value, nearest)) {
        mSteady.since = -1;
    }
    mSteady.support(time, calculation(), lux, above);
    return mSteady.due(time, kSteadyNs, lux);
}

void LuxGate::setOwnLeak(double clear) {
    mOwnLeak.store(clear, std::memory_order_relaxed);
}

void LuxGate::screenOff() {
    std::lock_guard<std::mutex> lock(mLock);
    mScreenOn = false;
    mRise.since = -1;
    mLasting.since = -1;
    mSteady.since = -1;
}

bool LuxGate::shouldSend(int32_t type, float lux, bool uncertain) {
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
    if (provenRise(time, lux)) {
        return true;
    }
    const int64_t boottime = android::elapsedRealtimeNano();
    const bool riseOver = riseDue(boottime, lux);
    if (lastingDue(boottime, lux)) {
        return true;
    }

    // Judge every value by the largest panel share seen recently: content may
    // change between the capture and the integration window.
    const double share = maxShare(time);
    if (uncertain) {
        mSteady.since = -1;
    } else if (steadyDue(boottime, lux, share)) {
        return true;
    }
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
    if ((reported >= value / band && reported <= value * band) ||
        (share >= kConfirmShare && lux < mReported && mReported <= maxAmbientLux(kOwnLeakError))) {
        hold = true;
        mPendingTime = -1;
    } else if (riseOver) {
        hold = false;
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
    // Delay only rises that would reach the hub. A high share alone
    // cannot reject a large median after confirmation. Keep falling
    // reports on their normal path so that a false high can recover.
    if (!hold && !riseOver && uncertain && mScreenOn && value > kRiseRatio * reported) {
        if (mRise.since < 0) {
            mRise.support(boottime, calculation(), lux, true);
        }
        hold = true;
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
    const double time = now();
    recordShare(time);
    if (mTablesLoaded && provenRise(time, lux)) {
        return false;
    }
    const int64_t boottime = android::elapsedRealtimeNano();
    const bool riseOver = riseDue(boottime, lux);
    if (lastingDue(boottime, lux) || riseOver) {
        return false;
    }
    mHolding = true;
    mLastLux = lux;
    if (mTablesLoaded && mPendingTime >= 0) {
        // A held value back in the band, or past it the other way, contradicts
        // the change being confirmed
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
    return mTablesLoaded ? panelClear(now()) : INFINITY;
}

double LuxGate::panelClear(double time) const {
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
    mRise.since = -1;
    mLasting.since = -1;
    mSteady.since = -1;
    mPendingTime = -1;
    mPendingCount = 0;
    mPendingSparse = false;
    mHolding = false;
    mScreenOn = true;
    mOwnLeak.store(NAN, std::memory_order_relaxed);
    mGeneration++;
}

uint32_t LuxGate::generation() {
    std::lock_guard<std::mutex> lock(mLock);
    return mGeneration;
}

bool LuxGate::sent(int32_t type, float lux, uint32_t generation) {
    std::lock_guard<std::mutex> lock(mLock);
    int32_t reportType;
    if (mAlgo == nullptr || generation != mGeneration || !std::isfinite(lux) || lux < 0) {
        return false;
    }
    memcpy(&reportType, static_cast<char*>(mAlgo) + kAlgoReportTypeOffset, sizeof(reportType));
    if (type != reportType) {
        return false;
    }
    mReported = lux;
    mRise.since = -1;
    mLasting.since = -1;
    mSteady.since = -1;
    mHolding = false;
    mPendingTime = -1;
    return true;
}

double LuxGate::now() {
    return static_cast<double>(android::elapsedRealtimeNano()) / 1e9;
}

}  // namespace als
