/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace als {

// Decides which frame commits need a new capture of the content over the
// sensor. Every capture delays the frame it lands on, and most commits change
// content elsewhere on the screen. A commit is only captured when the raw
// channels, once the sensor integrated the new frame, moved beyond their noise
// since a capture they agreed with. Content that keeps changing is captured
// once it settles, and lux is held back meanwhile. Whenever the sensor data
// cannot tell, every commit is captured as before.
//
// Times are CLOCK_BOOTTIME nanoseconds, the clock of sensor event timestamps.
class CaptureGate {
  public:
    static CaptureGate& instance();
    CaptureGate();

    // A frame was committed to the panel.
    void onCommit(int64_t now);
    // Raw C, R, G, B of a light sensor event. Returns true when a capture is
    // due, so that takeRequest() runs without waiting for its deadline.
    bool onSample(int64_t timestamp, int64_t now, const float* channels);
    // The library is about to receive a capture, requested by us or by itself.
    void onCapture(int64_t now);
    // Whether the panel is on; only then is content captured.
    void setActive(bool active);
    // The library calculated lux from the sample stamped stamp.
    void onCalculation(int64_t stamp);

    // Whether to request a capture now.
    bool takeRequest(int64_t now);
    // When takeRequest() has to run again at the latest, or -1.
    int64_t nextDeadline();
    // Whether lux computed now may pair a capture with content committed after
    // it, or still carry a result from before the capture that settled it. A
    // change of the clear channel beyond maxPanelClear, the most a full white
    // screen added recently, is ambient light and passes.
    // uncertain also describes motion when the capture hold budget is spent.
    bool unsettled(int64_t now, double maxPanelClear, bool& uncertain);
    // Whether the lux checked by unsettled() at now was held. Returns true
    // when a capture is due.
    bool account(int64_t now, bool held);
    // A lux value reached the hub.
    void onSent();

  private:
    enum class Mode {
        kLegacy,      // every commit is captured
        kEvaluating,  // a capture is checked against the samples around it
        kTrusted,     // the last capture shows what the sensor sees
        kUnsettled,   // content over the sensor is changing
    };

    static bool agrees(const double* reference, double count, const double* channels);
    void enter(Mode mode, int64_t now);
    // Without the evidence to decide, capture changed content as before
    void fallBack(int64_t now, bool capture = true);
    // Content under the sensor changes. Without lux holds left, fewer captures
    // than stock would only leave the library with an older image.
    void unsettle(int64_t now);
    // To Legacy, still capturing a commit that is pending
    void degrade(int64_t now);
    bool watching() const;
    // Spends and refills the hold credit up to now
    void tick(int64_t now);
    // The sensor reads the same, without a gap, for as long as commits take
    bool steady(int64_t now) const;
    // Results paired with the image installed at installed are outvoted by
    // ones from samples after from
    void startFlush(int64_t installed, int64_t from);
    // The hold episode is over
    void endHolds();
    // Results paired with a replaced image may still decide the reported lux
    bool flushing(int64_t now);
    // A commit not yet decided, and not covered by a request
    bool pendingCommit() const {
        return mCommitTime >= 0 && mCommitTime > std::max(mCoveredUntil, mRequestTime);
    }
    // A commit was reported after the request of the last capture, or of the
    // one in flight
    bool uncovered() const { return mLastCommit > std::max(mCoveredUntil, mRequestTime); }
    // The installed image predates a reported commit
    bool imageStale() const { return mLastCommit > mCoveredUntil; }
    // Whether the samples since the oldest frame a capture may show agree
    bool historyAgrees(int64_t since);
    bool holdLocked(int64_t now, double maxPanelClear);
    int64_t deadline() const;
    void adopt(const double* raw, int64_t captureTime);

    std::mutex mLock;
    bool mActive = true;
    Mode mMode = Mode::kLegacy;

    bool mHaveLast = false;
    double mLast[4] = {};
    int64_t mLastStamp = -1;
    int64_t mLastSample = -1;
    // Samples since mLastChange agree with mCandidate
    bool mHaveCandidate = false;
    double mCandidate[4] = {};
    int64_t mLastChange = -1;
    int64_t mLastChangeStamp = -1;
    int64_t mLastGap = -1;
    int64_t mWatchSince = -1;  // samples are awaited since
    struct Raw {
        int64_t stamp;
        double channels[4];
    };
    Raw mHistory[8] = {};
    size_t mHistoryCount = 0;

    bool mHaveReference = false;
    double mReference[4] = {};
    double mReferenceCount = 0;
    int64_t mReferenceTime = -1;
    // An excursion without a commit that could explain it: ambient light
    bool mAmbient = false;

    int64_t mCaptureTime = -1;
    // From a request or capture until its evaluation, every sample has to
    // agree with the one before it
    double mBefore[4] = {};
    bool mLatching = false;
    bool mLatchOk = false;
    Mode mEvaluatedFrom = Mode::kLegacy;
    int64_t mUnsettledSince = -1;
    // Lux may be held this much longer
    int64_t mHoldCredit;
    int64_t mCreditTime = -1;
    bool mHolding = false;    // the last report was held
    bool mExhausted = false;  // no holds until the credit partly refills
    // Since mFlushSince, results from samples stamped after mFlushFrom are
    // awaited
    int64_t mFlushSince = -1;
    int64_t mFlushFrom = -1;
    int64_t mCalculations[4] = {};  // stamps of the last calculations
    size_t mCalculationCount = 0;
    int64_t mNewestCalculation = -1;
    int64_t mLastRawChange = -1;  // samples last disagreed
    bool mHaveSent = false;
    double mSentClear = 0;  // clear channel when a lux value last reached the hub
    // The clear channel before the current holds, for ambient light escapes
    bool mHaveEscape = false;
    double mEscapeClear = 0;
    int64_t mEscapeSince = -1;      // first of the samples beyond the panel's reach
    double mPanelClear = INFINITY;  // maxPanelClear of the last report
    // Whether the samples since the request in flight agree with the last one
    double mRequestBefore[4] = {};
    bool mRequestLatchOk = false;
    bool mDoubtful = false;   // the last capture did not match the sensor

    int64_t mCommitTime = -1;  // newest commit not decided yet
    int64_t mLastCommit = -1;
    int64_t mCoveredUntil = -1;
    int64_t mRequestTime = -1;  // capture requested, not received yet
    int64_t mLastRequest = -1;
    bool mWant = false;
};

}  // namespace als
