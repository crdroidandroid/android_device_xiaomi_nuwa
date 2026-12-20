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

// Screen R, G, B the library computes for a full white screen.
constexpr std::array<double, 3> kWhiteInput = {127006377.83, 190933139.73, 104408060.56};

constexpr char kUnitCalibration[] = "/mnt/vendor/persist/sensors/lightSensorCali.json";
constexpr char kDefaultCalibration[] = "/odm/etc/sensors/config/lightSensorConfig.json";

// The leakage model of the library is off by up to about its own estimate when
// the content over the sensor is not uniform or changed during integration.
constexpr double kModelError = 1.0;
constexpr double kMaxShare = 0.95;
constexpr double kShareWindowSeconds = 1.2;
// A change measured while the panel dominates the reading has to be seen twice.
constexpr double kConfirmShare = 0.3;
constexpr double kConfirmWindowSeconds = 1.0;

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

bool LuxGate::consistent(float lux, float reported, double now, double* share) {
    double input[4], channels[4];
    memcpy(input, static_cast<char*>(mAlgo) + kAlgoInputOffset, sizeof(input));
    memcpy(channels, static_cast<char*>(mAlgo) + kAlgoChannelsOffset, sizeof(channels));

    *share = kMaxShare;
    if (channels[0] > 0 && std::isfinite(channels[0])) {
        const double leak = predictedLeak(input);
        if (std::isfinite(leak)) {
            *share = std::clamp(leak / channels[0], 0.0, kMaxShare);
        }
    }

    // Content may change between the capture and the integration window, so
    // judge every value by the largest panel share seen recently.
    mShares[mNextShare] = {now, *share};
    mNextShare = (mNextShare + 1) % mShares.size();
    double maxShare = 0;
    for (const auto& sample : mShares) {
        if (now - sample.time < kShareWindowSeconds) {
            maxShare = std::max(maxShare, sample.share);
        }
    }

    const double band = 1 + kModelError * maxShare / (1 - maxShare);
    return reported >= lux / band && reported <= lux * band;
}

void LuxGate::beforeSensorEvent() {
    std::lock_guard<std::mutex> lock(mLock);
    if (mRestore && mReported >= 0) {
        memcpy(static_cast<char*>(mAlgo) + kAlgoLastSentLuxOffset, &mReported, sizeof(mReported));
    }
    mRestore = false;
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
    if (mReported < 0 || !mTablesLoaded) {
        return true;
    }

    const double now = static_cast<double>(android::elapsedRealtimeNano()) / 1e9;
    // The library smooths its output: after an error it walks back towards the
    // true value over a few seconds. Steps towards the reported value are that
    // recovery, not a change of the ambient light.
    const bool converging =
            previous >= 0 && std::fabs(lux - mReported) < std::fabs(previous - mReported) * 0.99f;
    double share;
    bool hold = consistent(lux, mReported, now, &share) || converging;
    if (hold) {
        mPendingTime = -1;
    } else if (share >= kConfirmShare &&
               (mPendingTime < 0 || now - mPendingTime > kConfirmWindowSeconds)) {
        mPendingTime = now;
        hold = true;
    } else {
        mPendingTime = -1;
    }
    if (hold) {
        // The library stores what it computed, so make it compare its next
        // values against the reported one again.
        mRestore = true;
        return false;
    }
    return true;
}

void LuxGate::sent(float lux) {
    std::lock_guard<std::mutex> lock(mLock);
    mReported = lux;
    mRestore = false;
}

void LuxGate::reset() {
    std::lock_guard<std::mutex> lock(mLock);
    mLastLux = -1.0f;
    mReported = -1.0f;
    mPendingTime = -1;
    mRestore = false;
}

}  // namespace als
