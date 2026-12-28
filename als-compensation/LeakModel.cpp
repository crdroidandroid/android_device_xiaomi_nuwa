/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "LeakModel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "LeakModelData.h"

namespace als {

namespace {

constexpr int kWidth = 1440, kHeight = 3200;
// Load guessed from the sensor region alone, as a + b * its own load
constexpr double kGuessBase = 0.3, kGuessSlope = 0.5;

double spread(size_t k, double x, double y) {
    const double* p = model::kPsf[k];
    const double dx = x - p[0], dy = y - p[1];
    return std::exp(-0.5 * ((dx / p[2]) * (dx / p[2]) + (dy / p[3]) * (dy / p[3]))) +
           p[4] * std::pow(1 + (dx * dx + dy * dy) / (p[5] * p[5]), -p[6]);
}

}  // namespace

namespace {

// Fine near the photodiodes, coarser further out; cells are read at two
// pseudo-random pixels so that periodic content cannot alias.
constexpr int kCoreX0 = 790, kCoreX1 = 941, kCoreY0 = 40, kCoreY1 = 191;
constexpr int kNearX0 = 601, kNearX1 = 1125, kNearY0 = 0, kNearY1 = 401;
constexpr int kNearCell = 4, kFarCell = 32, kLoadCell = 8;

uint32_t mix(uint32_t a, uint32_t b) {
    uint32_t h = a * 0x9e3779b1u ^ (b + 0x7f4a7c15u) * 0x85ebca77u;
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return h;
}

}  // namespace

LeakModel::LeakModel() {
    struct Region {
        int x, y, w, h;
    };
    std::vector<Region> cells;
    for (int y = kCoreY0; y < kCoreY1; y++) {
        for (int x = kCoreX0; x < kCoreX1; x++) cells.push_back({x, y, 1, 1});
    }
    // Cells keep to one zone: split at the zone edges
    auto tile = [&cells](int x0, int x1, int y0, int y1, int size) {
        for (int y = y0; y < y1; y += size) {
            for (int x = x0; x < x1; x += size) {
                cells.push_back({x, y, std::min(size, x1 - x), std::min(size, y1 - y)});
            }
        }
    };
    // Near zone around the core, in rows and columns that avoid it
    tile(kNearX0, kNearX1, kNearY0, kCoreY0, kNearCell);
    tile(kNearX0, kNearX1, kCoreY1, kNearY1, kNearCell);
    tile(kNearX0, kCoreX0, kCoreY0, kCoreY1, kNearCell);
    tile(kCoreX1, kNearX1, kCoreY0, kCoreY1, kNearCell);
    tile(0, kNearX0, 0, kNearY1, kFarCell);
    tile(kNearX1, kWidth, 0, kNearY1, kFarCell);
    tile(0, kWidth, kNearY1, kHeight, kFarCell);

    std::vector<std::array<double, 4>> weights(cells.size());
    double total[4] = {};
    for (size_t i = 0; i < cells.size(); i++) {
        const Region& c = cells[i];
        for (size_t k = 0; k < 4; k++) {
            weights[i][k] = spread(k, c.x + c.w / 2.0, c.y + c.h / 2.0) * c.w * c.h;
            total[k] += weights[i][k];
        }
    }
    mRoiWeights.assign(kRoi * 4, 0);
    for (size_t i = 0; i < cells.size(); i++) {
        const Region& c = cells[i];
        float w[4];
        for (size_t k = 0; k < 4; k++) w[k] = static_cast<float>(weights[i][k] / total[k]);
        // Without the full frame, the region's nearest pixel stands in
        const int rx = std::clamp(static_cast<int>(std::floor(c.x + c.w / 2.0)), kRoiX0, kRoiX1 - 1) - kRoiX0;
        const int ry = std::clamp(static_cast<int>(std::floor(c.y + c.h / 2.0)), kRoiY0, kRoiY1 - 1) - kRoiY0;
        for (size_t k = 0; k < 4; k++) mRoiWeights[(ry * (kRoiX1 - kRoiX0) + rx) * 4 + k] += w[k];
        const int n = c.w * c.h == 1 ? 1 : 2;
        const uint32_t h = mix(c.x, c.y);
        for (int s = 0; s < n; s++) {
            const int px = c.x + static_cast<int>(((h >> (16 * s)) & 0xff) % c.w);
            const int py = c.y + static_cast<int>(((h >> (16 * s + 8)) & 0xff) % c.h);
            Sample sample = {px, py, {}};
            for (size_t k = 0; k < 4; k++) sample.weight[k] = w[k] / n;
            mSamples.push_back(sample);
        }
    }
    for (int y = 0; y < kHeight; y += kLoadCell) {
        for (int x = 0; x < kWidth; x += kLoadCell) {
            const uint32_t h = mix(x + 7919, y + 104729);
            mLoadPixels.push_back(((y + (h >> 8) % kLoadCell) << 16) | (x + h % kLoadCell));
        }
    }
    clear();
}

void LeakModel::clear() {
    std::lock_guard<std::mutex> lock(mLock);
    for (Image& image : mImages) image.valid = false;
}

void LeakModel::setFrame(const uint8_t* buffer, int pitch, int rows, bool full,
                         const std::array<double, 3>& sums) {
    if (buffer == nullptr || pitch < kWidth || rows < kHeight) {
        return;
    }
    alignas(16) float near[3][256][4] = {};
    float frame[3][256] = {};
    auto add = [&near](const uint8_t* px, const float* w) {
        for (size_t p = 0; p < 3; p++) {
            float* slot = near[p][px[p]];
            for (size_t k = 0; k < 4; k++) slot[k] += w[k];
        }
    };
    if (full) {
        for (const Sample& s : mSamples) {
            add(buffer + 3 * (static_cast<size_t>(s.y) * pitch + s.x), s.weight);
        }
        const float share = 1.0f / mLoadPixels.size();
        for (uint32_t packed : mLoadPixels) {
            const uint8_t* px = buffer + 3 * (static_cast<size_t>(packed >> 16) * pitch + (packed & 0xffff));
            for (size_t p = 0; p < 3; p++) frame[p][px[p]] += share;
        }
    } else {
        const float share = 1.0f / kRoi;
        for (int y = kRoiY0; y < kRoiY1; y++) {
            const uint8_t* row = buffer + 3 * (static_cast<size_t>(y) * pitch + kRoiX0);
            for (int x = 0; x < kRoiX1 - kRoiX0; x++) {
                add(row + 3 * x, &mRoiWeights[((y - kRoiY0) * (kRoiX1 - kRoiX0) + x) * 4]);
                for (size_t p = 0; p < 3; p++) frame[p][row[3 * x + p]] += share;
            }
        }
    }
    std::lock_guard<std::mutex> lock(mLock);
    mNewest = (mNewest + 1) % kHistory;
    Image& image = mImages[mNewest];
    memcpy(image.near, near, sizeof(image.near));
    memcpy(image.frame, frame, sizeof(image.frame));
    image.full = full;
    image.sums = sums;
    image.valid = true;
}

bool LeakModel::leak(double bl, const double* sums, std::array<double, 4>* out) {
    using namespace model;
    if (!std::isfinite(bl) || bl <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mLock);
    // Only the very image the library calculates with. Images that differ only
    // where the library does not look give it the same sums: then it is not
    // known which one it uses.
    const Image* image = nullptr;
    for (const Image& candidate : mImages) {
        if (!candidate.valid || candidate.sums != std::array<double, 3>{sums[0], sums[1], sums[2]}) {
            continue;
        }
        if (image != nullptr && (image->full != candidate.full ||
                                 memcmp(image->near, candidate.near, sizeof(image->near)) != 0 ||
                                 memcmp(image->frame, candidate.frame, sizeof(image->frame)) != 0)) {
            return false;
        }
        image = &candidate;
    }
    if (image == nullptr) {
        return false;
    }
    // Counts are interpolated between the measured backlight levels around bl
    const double level = std::clamp(bl, kBacklight[0], kBacklight[kLevels - 1]);
    int upper = 1;
    while (upper + 1 < kLevels && kBacklight[upper] < level) upper++;
    const double t = (level - kBacklight[upper - 1]) / (kBacklight[upper] - kBacklight[upper - 1]);
    out->fill(0);
    for (int j = upper - 1; j <= upper; j++) {
        const double share = j == upper ? t : 1 - t;
        if (share == 0) {
            continue;
        }
        // Linear light of each code, straight between the measured codes
        double linear[256];
        int i = 0;
        for (int c = 0; c < 256; c++) {
            while (i < 9 && kCodes[i] < c) i++;
            const double x = i > 0 ? kCodes[i - 1] : 0, y = i > 0 ? kLinear[j][i - 1] : 0;
            linear[c] = y + (kLinear[j][i] - y) * std::min(1.0, (c - x) / (kCodes[i] - x));
        }
        double load = 0;
        for (size_t p = 0; p < 3; p++) {
            double mean = 0;
            for (int c = 0; c < 256; c++) mean += image->frame[p][c] * linear[c];
            load += kCurrent[p] * mean;
        }
        if (!image->full) {
            // Guessed from the sensor region alone
            load = kGuessBase + kGuessSlope * load;
        }
        const double gain = 1 + kLoadSlope[j] * (1 - std::clamp(load, 0.0, 1.0));
        for (size_t k = 0; k < 4; k++) {
            double sum = 0;
            for (size_t p = 0; p < 3; p++) {
                double q = 0;
                for (int c = 0; c < 256; c++) q += image->near[p][c][k] * linear[c];
                sum += kMatrix[j][k][p] * q;
            }
            (*out)[k] += share * gain * sum;
        }
    }
    return true;
}

}  // namespace als
