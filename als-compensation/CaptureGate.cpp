/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "CaptureGate.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

namespace als {

namespace {

constexpr int64_t kMs = 1000000;

// A sample stamped this long after a commit or capture integrated only the
// frame that followed it: integration ends about 27 ms before the stamp and
// lasts about 50 ms, and the frame reaches the panel within a refresh.
constexpr int64_t kSettle = 150 * kMs;
// Samples are about 50 ms apart and arrive in bursts up to about 200 ms late.
constexpr int64_t kMaxStampGap = 120 * kMs;
constexpr int64_t kSilence = 350 * kMs;
constexpr int64_t kMaxEventLag = 1000 * kMs;
constexpr int64_t kMaxEventLead = 20 * kMs;
constexpr int64_t kCaptureTimeout = 300 * kMs;
// A capture the library takes by itself may show a frame from this long ago.
constexpr int64_t kCaptureAge = 150 * kMs;
// The kernel reports a commit within 450 ms. A change that started this long
// after the last commit, with none reported since it ended, is ambient light.
constexpr int64_t kCommitInfluence = 500 * kMs;
constexpr int64_t kCommitReportDelay = 450 * kMs;
// Content is captured at least this often while it keeps changing.
constexpr int64_t kMaxReferenceAge = 5000 * kMs;
// Content in motion is captured when two samples agree, at the stock rate at
// most, and at least once a second, as long as commits came after the last
// capture.
constexpr int64_t kSettledInterval = 300 * kMs;
constexpr int64_t kMaxUnsettled = 1000 * kMs;
// Lux stays held this long at most, which covers a fling with its coast;
// content that keeps changing is then captured on every commit again.
constexpr int64_t kMaxHold = 4000 * kMs;
// Holds across episodes draw on the same budget, spent while lux is held and
// refilled while the sensor reads steady, so that a lasting change of the
// ambient light passes even while content keeps changing.
constexpr int64_t kHoldResume = 1000 * kMs;
// The library reports the median of its last three results. Two results
// calculated after a capture, from samples of settled content, outvote one
// from before it. Within a second of a capture it calculates once, then about
// every 200 ms.
constexpr size_t kFlushCalculations = 2;
constexpr int64_t kMaxFlush = 2000 * kMs;
constexpr int64_t kMinRequestInterval = 150 * kMs;
constexpr double kPanelMargin = 1.25;
// Ambient light that stays this long at a new level is no longer a change
constexpr int64_t kMaxEscape = 2000 * kMs;

// Noise of each raw channel at count x: sqrt(a2 + c * x + (b * x)^2), fitted
// to static black and white screens at several backlight levels.
constexpr double kNoiseA2[4] = {0.40, 0.30, 0.40, 0.30};
constexpr double kNoiseC[4] = {0.0044, 0.0026, 0.0026, 0.0024};
constexpr double kNoiseB[4] = {0.00172, 0.00168, 0.00166, 0.00154};
constexpr double kNoiseLimit = 4.0;
constexpr double kMaxReferenceSamples = 4;

}  // namespace

CaptureGate& CaptureGate::instance() {
    static CaptureGate gate;
    return gate;
}

CaptureGate::CaptureGate() : mHoldCredit(kMaxHold) {}

void CaptureGate::tick(int64_t now) {
    if (mCreditTime >= 0 && now > mCreditTime) {
        const int64_t step = now - mCreditTime;
        if (mHolding) {
            mHoldCredit = std::max(mHoldCredit - step, int64_t{0});
        } else if (!mExhausted || steady(now)) {
            // Spent credit only returns while the sensor reads steady
            mHoldCredit = std::min(mHoldCredit + step, kMaxHold);
        }
    }
    mCreditTime = std::max(mCreditTime, now);
    // A hold ends with a report that passes, or once nothing would be held
    if (mHolding && steady(now) && !flushing(now)) {
        endHolds();
    }
    if (mHoldCredit == 0) {
        mExhausted = true;
    } else if (mHoldCredit >= kHoldResume) {
        mExhausted = false;
    }
    if (mExhausted && mMode == Mode::kUnsettled) {
        degrade(now);
    }
}

void CaptureGate::endHolds() {
    mHolding = false;
    // Ambient light is judged against what the sensor reads now
    if (mHaveLast) {
        mEscapeClear = mLast[0];
        mHaveEscape = true;
    }
}

bool CaptureGate::steady(int64_t now) const {
    return mHaveLast && now - mLastSample < kSilence && now - mLastChange >= kCommitReportDelay &&
           now - mLastGap >= kCommitReportDelay;
}

void CaptureGate::startFlush(int64_t installed, int64_t from) {
    if (mFlushSince >= 0 && mFlushSince == installed) {
        // Same image: its deadline stays, results have to be newer still
        mFlushFrom = std::max(mFlushFrom, from);
        return;
    }
    mFlushSince = installed;
    mFlushFrom = std::max(installed, from);
}

bool CaptureGate::flushing(int64_t now) {
    if (mFlushSince < 0) {
        return false;
    }
    // Samples taken while the content still changed do not count
    const int64_t from = std::max(mFlushFrom, mLastChangeStamp + kSettle);
    size_t clean = 0;
    for (size_t i = 0; i < std::min(mCalculationCount, std::size(mCalculations)); i++) {
        clean += mCalculations[i] > from;
    }
    if (clean >= kFlushCalculations || now - mFlushSince >= kMaxFlush) {
        mFlushSince = -1;
        return false;
    }
    return true;
}

void CaptureGate::onCalculation(int64_t stamp) {
    std::lock_guard<std::mutex> lock(mLock);
    // Stamps are sensor times and grow; a repeated or older one is a result
    // already counted, read late by another thread
    if (stamp < 0 || stamp <= mNewestCalculation) {
        return;
    }
    mNewestCalculation = stamp;
    mCalculations[mCalculationCount++ % std::size(mCalculations)] = stamp;
}

bool CaptureGate::agrees(const double* reference, double count, const double* channels) {
    for (size_t i = 0; i < 4; i++) {
        const double x = std::max(reference[i], 0.0);
        const double sigma = std::sqrt(kNoiseA2[i] + kNoiseC[i] * x + kNoiseB[i] * kNoiseB[i] * x * x);
        if (std::fabs(channels[i] - reference[i]) > kNoiseLimit * sigma * std::sqrt(1 + 1 / count)) {
            return false;
        }
    }
    return true;
}

void CaptureGate::enter(Mode mode, int64_t now) {
    if (mode == Mode::kUnsettled) {
        if (mUnsettledSince < 0) {
            mUnsettledSince = now;
        }
        mCommitTime = -1;
    } else {
        mUnsettledSince = -1;
        mDoubtful = false;
    }
    if (!watching()) {
        mWatchSince = now;
    }
    mAmbient = false;
    mMode = mode;
}

void CaptureGate::fallBack(int64_t now, bool capture) {
    const bool changed = pendingCommit() || (mUnsettledSince >= 0 && uncovered());
    enter(Mode::kLegacy, now);
    mCommitTime = -1;
    if (capture && changed) {
        mWant = true;
    }
}

void CaptureGate::degrade(int64_t now) {
    const bool pending = uncovered();
    fallBack(now, false);
    mWant = mWant || pending;
}

void CaptureGate::unsettle(int64_t now) {
    if (mExhausted) {
        degrade(now);
    } else {
        enter(Mode::kUnsettled, now);
    }
}

void CaptureGate::adopt(const double* raw, int64_t captureTime) {
    // Ambient light is judged against the reading from before any hold
    if (!mHaveEscape || (!mHolding && mFlushSince < 0 && mMode != Mode::kUnsettled)) {
        mEscapeClear = raw[0];
        mHaveEscape = true;
    }
    memcpy(mReference, raw, sizeof(mReference));
    mReferenceCount = 1;
    mHaveReference = true;
    mReferenceTime = captureTime;
}

bool CaptureGate::watching() const {
    return (mMode == Mode::kTrusted && mCommitTime >= 0) || mMode == Mode::kEvaluating ||
           mMode == Mode::kUnsettled;
}

void CaptureGate::onCommit(int64_t now) {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mActive) {
        return;
    }
    tick(now);
    mLastCommit = now;
    switch (mMode) {
        case Mode::kLegacy:
            mWant = true;
            break;
        case Mode::kEvaluating:
            mCommitTime = now;
            break;
        case Mode::kTrusted:
            if (now - mReferenceTime >= kMaxReferenceAge) {
                mCommitTime = -1;
                mWant = true;
            } else if (mAmbient) {
                unsettle(now);
            } else {
                if (mCommitTime < 0) {
                    mWatchSince = now;
                }
                mCommitTime = now;
            }
            break;
        case Mode::kUnsettled:
            break;
    }
}

bool CaptureGate::onSample(int64_t timestamp, int64_t now, const float* channels) {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mActive) {
        return false;
    }
    const int64_t before = deadline();
    double raw[4];
    bool valid = now - timestamp >= -kMaxEventLead && now - timestamp <= kMaxEventLag &&
                 (!mHaveLast || timestamp > mLastStamp);
    for (size_t i = 0; i < 4; i++) {
        raw[i] = channels[i];
        valid = valid && std::isfinite(raw[i]) && raw[i] >= 0;
    }
    if (!valid) {
        // The library pauses on these, or the clocks do not match
        mHaveLast = false;
        mHaveCandidate = false;
        mLastRawChange = -1;
        mHistoryCount = 0;
        mLatchOk = false;
        mRequestLatchOk = false;
        if (mMode != Mode::kLegacy) {
            fallBack(now);
        }
        tick(now);
        const int64_t after = deadline();
        return mWant || (after >= 0 && (before < 0 || after < before));
    }
    const int64_t gap = mHaveLast ? timestamp - mLastStamp : kMaxStampGap + 1;
    const bool stable = mHaveLast && agrees(mLast, 1, raw);
    memcpy(mLast, raw, sizeof(mLast));
    mHaveLast = true;
    mLastStamp = timestamp;
    mLastSample = now;
    if (!mHaveEscape || std::fabs(raw[0] - mEscapeClear) <= mPanelClear * kPanelMargin) {
        mEscapeSince = -1;
    } else if (mEscapeSince < 0) {
        mEscapeSince = now;
    } else if (now - mEscapeSince >= kMaxEscape) {
        mEscapeClear = raw[0];
        mEscapeSince = -1;
    }
    if (gap > kMaxStampGap) {
        mLastGap = now;
    }
    if (!mHaveCandidate || !agrees(mCandidate, 1, raw)) {
        if (mHaveCandidate) {
            mLastRawChange = now;
        }
        memcpy(mCandidate, raw, sizeof(mCandidate));
        mHaveCandidate = true;
        mLastChange = now;
        mLastChangeStamp = timestamp;
    }
    Raw& entry = mHistory[mHistoryCount++ % std::size(mHistory)];
    entry.stamp = timestamp;
    memcpy(entry.channels, raw, sizeof(entry.channels));
    if (mLatching && (gap > kMaxStampGap || !agrees(mBefore, 1, raw))) {
        mLatchOk = false;
    }
    if (mRequestTime >= 0 && (gap > kMaxStampGap || !agrees(mRequestBefore, 1, raw))) {
        mRequestLatchOk = false;
    }
    // Lasting agreement, without a gap in the samples
    const bool settled = now - mLastChange >= kCommitReportDelay &&
                         timestamp - mLastChangeStamp >= kCommitReportDelay &&
                         now - mLastGap >= kCommitReportDelay;

    switch (mMode) {
        case Mode::kLegacy:
            break;
        case Mode::kEvaluating:
            if (timestamp < mCaptureTime + kSettle) {
                break;
            }
            // Content that did not change around the capture is what it shows
            mLatching = false;
            if (mLatchOk) {
                enter(Mode::kTrusted, now);
                adopt(raw, mCaptureTime);
                if (mCommitTime >= 0 && timestamp >= mCommitTime + kSettle) {
                    mCommitTime = -1;
                }
            } else if (mEvaluatedFrom == Mode::kLegacy) {
                fallBack(now);
            } else {
                unsettle(now);
                mDoubtful = mMode == Mode::kUnsettled;
            }
            break;
        case Mode::kTrusted:
            if (agrees(mReference, mReferenceCount, raw)) {
                if (mReferenceCount < kMaxReferenceSamples) {
                    for (size_t i = 0; i < 4; i++) {
                        mReference[i] = (mReference[i] * mReferenceCount + raw[i]) /
                                        (mReferenceCount + 1);
                    }
                    mReferenceCount++;
                }
                mAmbient = false;
                if (mCommitTime < 0) {
                    break;
                }
                if (gap > kMaxStampGap) {
                    // The frame may have shown between two integrations
                    mCommitTime = -1;
                    mWant = true;
                } else if (timestamp >= mCommitTime + kSettle) {
                    // The sensor saw the committed frame and nothing over it changed
                    mCommitTime = -1;
                }
            } else if (mCommitTime >= 0 || timestamp - mLastCommit < kCommitInfluence) {
                unsettle(now);
            } else if (!mAmbient) {
                mAmbient = true;
            } else if (settled && mLastChangeStamp - mLastCommit >= kCommitInfluence) {
                // No commit since the change: the last capture still shows the content
                adopt(raw, mReferenceTime);
                mAmbient = false;
            }
            break;
        case Mode::kUnsettled:
            if (now - mUnsettledSince >= kMaxHold) {
                const bool pending = uncovered();
                enter(Mode::kLegacy, now);
                mWant = mWant || pending;
            } else if (uncovered()) {
                if ((stable && (mLastRequest < 0 || now - mLastRequest >= kSettledInterval)) ||
                    now - std::max(mLastRequest, mUnsettledSince) >= kMaxUnsettled) {
                    mWant = true;
                }
            } else if (!imageStale() && mRequestTime < 0 && settled &&
                       now - mCoveredUntil >= kCommitReportDelay) {
                // Nothing was committed since the last capture, so it shows the
                // content; results from before the change settled still count
                startFlush(mCaptureTime, mLastChangeStamp);
                enter(Mode::kTrusted, now);
                adopt(raw, mCoveredUntil);
            }
            break;
    }
    tick(now);
    const int64_t after = deadline();
    return mWant || (after >= 0 && (before < 0 || after < before));
}

void CaptureGate::onCapture(int64_t now) {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mActive) {
        return;
    }
    tick(now);
    // The image it replaces was wrong over the sensor: results paired with it
    // remain in the library's median
    if (mMode == Mode::kUnsettled || mDoubtful ||
        (mMode == Mode::kEvaluating && (mEvaluatedFrom == Mode::kUnsettled || !mLatchOk))) {
        startFlush(now, now);
    }
    if (mMode != Mode::kEvaluating) {
        mEvaluatedFrom = mMode;
    }
    mMode = Mode::kEvaluating;
    mWatchSince = now;
    mAmbient = false;
    // The capture may also be one the library took by itself, of an older frame
    if (mRequestTime >= 0) {
        // Samples are compared since the request
        mCoveredUntil = mRequestTime;
        memcpy(mBefore, mRequestBefore, sizeof(mBefore));
        mLatchOk = mRequestLatchOk && historyAgrees(now - kCaptureAge);
    } else {
        mCoveredUntil = std::max(mCoveredUntil, now - kCaptureAge);
        mLatchOk = historyAgrees(now - kCaptureAge);
        const size_t last = (mHistoryCount + std::size(mHistory) - 1) % std::size(mHistory);
        memcpy(mBefore, mHistory[last].channels, sizeof(mBefore));
    }
    mLatching = true;
    mRequestTime = -1;
    mCaptureTime = now;
}

bool CaptureGate::historyAgrees(int64_t since) {
    const size_t count = std::min(mHistoryCount, std::size(mHistory));
    size_t base = mHistoryCount;
    for (size_t i = mHistoryCount - count; i < mHistoryCount; i++) {
        if (mHistory[i % std::size(mHistory)].stamp <= since) {
            base = i;
        }
    }
    if (base == mHistoryCount) {
        return false;
    }
    const Raw& reference = mHistory[base % std::size(mHistory)];
    for (size_t i = base + 1; i < mHistoryCount; i++) {
        const Raw& raw = mHistory[i % std::size(mHistory)];
        const Raw& previous = mHistory[(i - 1) % std::size(mHistory)];
        if (raw.stamp - previous.stamp > kMaxStampGap ||
            !agrees(reference.channels, 1, raw.channels)) {
            return false;
        }
    }
    return true;
}

void CaptureGate::setActive(bool active) {
    std::lock_guard<std::mutex> lock(mLock);
    if (active == mActive) {
        return;
    }
    mActive = active;
    mMode = Mode::kLegacy;
    mHaveLast = false;
    mHaveCandidate = false;
    mLastRawChange = -1;
    mHaveSent = false;
    mHistoryCount = 0;
    mLatching = false;
    mHaveReference = false;
    mAmbient = false;
    mUnsettledSince = -1;
    mFlushSince = -1;
    mCalculationCount = 0;
    mNewestCalculation = -1;
    mDoubtful = false;
    mHaveEscape = false;
    mEscapeSince = -1;
    mPanelClear = INFINITY;
    mHoldCredit = kMaxHold;
    mCreditTime = -1;
    mHolding = false;
    mExhausted = false;
    mRequestLatchOk = false;
    mCommitTime = -1;
    mLastCommit = -1;
    mCoveredUntil = -1;
    mRequestTime = -1;
    mLastRequest = -1;
    mWant = false;
}

bool CaptureGate::takeRequest(int64_t now) {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mActive) {
        return false;
    }
    tick(now);
    if (mRequestTime >= 0 && now - mRequestTime >= kCaptureTimeout) {
        // The library dropped it: not armed yet, or the capture failed. Only
        // commits after the request are captured, as they would be without
        // the gate.
        const bool newer = mLastCommit > mRequestTime;
        mRequestTime = -1;
        if (mMode != Mode::kLegacy) {
            fallBack(now, false);
        }
        mWant = mWant || newer;
    }
    if (watching() && now - std::max(mLastSample, mWatchSince) >= kSilence) {
        fallBack(now);
    }
    if (!mWant || mRequestTime >= 0 ||
        (mLastRequest >= 0 && now - mLastRequest < kMinRequestInterval)) {
        return false;
    }
    mWant = false;
    mRequestTime = now;
    mLastRequest = now;
    memcpy(mRequestBefore, mLast, sizeof(mRequestBefore));
    mRequestLatchOk = mHaveLast && now - mLastStamp <= kSilence;
    return true;
}

int64_t CaptureGate::deadline() const {
    int64_t deadline = -1;
    auto earliest = [&deadline](int64_t time) {
        deadline = deadline < 0 ? time : std::min(deadline, time);
    };
    if (mRequestTime >= 0) {
        earliest(mRequestTime + kCaptureTimeout);
    } else if (mWant && mLastRequest >= 0) {
        earliest(mLastRequest + kMinRequestInterval);
    }
    if (watching()) {
        earliest(std::max(mLastSample, mWatchSince) + kSilence);
    }
    return deadline;
}

int64_t CaptureGate::nextDeadline() {
    std::lock_guard<std::mutex> lock(mLock);
    return mActive ? deadline() : -1;
}

bool CaptureGate::unsettled(int64_t now, double maxPanelClear, bool& uncertain) {
    std::lock_guard<std::mutex> lock(mLock);
    tick(now);
    mPanelClear = maxPanelClear;
    // A black capture can coincide with a bright integration, even across
    // several callbacks. Use raw motion independently of mode and credit.
    uncertain = mActive && mHaveLast && mLastCommit >= 0 &&
                now - mLastCommit < kCommitInfluence && now - mLastSample < kSilence &&
                mLastRawChange >= 0 && now - mLastRawChange < kCommitReportDelay &&
                maxPanelClear > 0 && std::isfinite(maxPanelClear) &&
                !(mHaveSent && mLast[0] - mSentClear > maxPanelClear * kPanelMargin);
    return !mExhausted && holdLocked(now, maxPanelClear);
}

bool CaptureGate::account(int64_t now, bool held) {
    std::lock_guard<std::mutex> lock(mLock);
    if (!mActive) {
        return false;
    }
    tick(now);
    if (mHolding && !held) {
        endHolds();
    }
    mHolding = held;
    return mWant;
}

void CaptureGate::onSent() {
    std::lock_guard<std::mutex> lock(mLock);
    if (mActive && mHaveLast) {
        mSentClear = mLast[0];
        mHaveSent = true;
    }
}

bool CaptureGate::holdLocked(int64_t now, double maxPanelClear) {
    const bool escaped = mHaveEscape && mHaveLast &&
                         std::fabs(mLast[0] - mEscapeClear) > maxPanelClear * kPanelMargin;
    if (mActive && mMode != Mode::kLegacy && flushing(now)) {
        return !escaped;
    }
    // The library pairs a capture with the next sample, which may already show
    // content committed after the capture
    // A capture already contradicted by the sensor is as doubtful as a failed one
    const bool failing = mMode == Mode::kEvaluating && mEvaluatedFrom != Mode::kLegacy &&
                         !mLatchOk;
    const bool moving = mMode == Mode::kUnsettled ||
                        (mMode == Mode::kEvaluating &&
                         (mEvaluatedFrom == Mode::kUnsettled || imageStale() || failing));
    // Commits are reported up to kCommitReportDelay late, so content may still
    // change unnoticed that long after the last one
    const bool changing = imageStale() || mDoubtful || failing ||
                          now - mLastCommit < kCommitReportDelay;
    if (!mActive || !moving || !changing ||
        (mUnsettledSince >= 0 && now - mUnsettledSince >= kMaxHold)) {
        return false;
    }
    return !escaped;
}

}  // namespace als
