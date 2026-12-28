/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "StockLeak.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>

#include <android-base/logging.h>
#include <json/json.h>

namespace als {

namespace {

// Addresses in vendor.xiaomi.sensor.citsensorservice@2.0-impl.so, whose
// read-only segment maps at offset 0.
constexpr size_t kNetworkLow = 0x2caf0;   // backlight up to 900
constexpr size_t kNetworkHigh = 0x16ff0;  // above 900
constexpr size_t kOutputBias[2][4] = {{0x123d0, 0x123d8, 0x124b8, 0x124d8},
                                      {0x123c0, 0x123c8, 0x124d0, 0x124e8}};
constexpr size_t kExponent[2][4] = {{0x123b0, 0x123b8, 0x124f0, 0x124a0},
                                    {0x12450, 0x12458, 0x124b0, 0x124f8}};
constexpr size_t kSizes[] = {4, 128, 64, 32, 4};
// Weights of the 21 x 21 tiles of 5 x 5 pixels per primary, from (810, 70)
constexpr size_t kTileWeights[3] = {0x14668, 0x15430, 0x161f8};
constexpr int kTileX = 810, kTileY = 70;
// FNV-1a of both networks, the constants above and the tile weights, in that order
constexpr uint64_t kExpectedHash = 0xc0c1361bd2f79e0dULL;

double readDouble(const uint8_t* base, size_t address) {
    double value;
    memcpy(&value, base + address, sizeof(value));
    return value;
}

bool parseTable(const Json::Value& rows, std::vector<std::array<double, 5>>* out) {
    if (!rows.isArray()) {
        return false;
    }
    out->clear();
    for (const auto& row : rows) {
        if (!row.isString()) {
            return false;
        }
        std::istringstream fields(row.asString());
        std::array<double, 5> values;
        for (size_t i = 0; i < values.size(); i++) {
            char comma = ',';
            if ((i > 0 && !(fields >> comma)) || comma != ',' || !(fields >> values[i]) ||
                !std::isfinite(values[i])) {
                return false;
            }
        }
        out->push_back(values);
    }
    return !out->empty();
}

bool parseGroup(const char* path, const char* group, std::vector<std::array<double, 5>>* white,
                std::vector<std::array<double, 5>>* blue) {
    std::ifstream file(path);
    if (!file) {
        return false;
    }
    Json::Value root;
    Json::CharReaderBuilder builder;
    std::string errors;
    if (!Json::parseFromStream(builder, file, &root, &errors)) {
        return false;
    }
    const Json::Value& cali = root["Cct"][group];
    return parseTable(cali["data_w"], white) && parseTable(cali["data_b"], blue);
}

// The library's row lookup: the pair whose levels enclose bl, else the last
// pair at the last level.
std::array<double, 4> interpolate(const std::vector<std::array<double, 5>>& rows, double bl,
                                  size_t i) {
    const auto& a = rows[i - 1];
    const auto& b = rows[i];
    std::array<double, 4> out;
    for (size_t c = 0; c < 4; c++) {
        out[c] = a[c + 1] + (b[c + 1] - a[c + 1]) * (bl - a[0]) / (b[0] - a[0]);
    }
    return out;
}

}  // namespace

bool StockLeak::init(const uint8_t* base, const char* unitCalibration,
                     const char* defaultCalibration) {
    mReady = false;
    uint64_t hash = 1469598103934665603ULL;
    auto mix = [&hash](const void* data, size_t size) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < size; i++) {
            hash = (hash ^ bytes[i]) * 1099511628211ULL;
        }
    };
    const size_t starts[2] = {kNetworkLow, kNetworkHigh};
    for (size_t n = 0; n < 2; n++) {
        size_t address = starts[n];
        for (size_t l = 0; l < 4; l++) {
            Layer& layer = mNetworks[n].layers[l];
            layer.in = kSizes[l];
            layer.out = kSizes[l + 1];
            layer.weights.resize(layer.in * layer.out);
            memcpy(layer.weights.data(), base + address, layer.weights.size() * sizeof(double));
            mix(base + address, layer.weights.size() * sizeof(double));
            address += layer.weights.size() * sizeof(double);
            layer.bias.clear();
            if (l < 3) {
                layer.bias.resize(layer.out);
                memcpy(layer.bias.data(), base + address, layer.out * sizeof(double));
                mix(base + address, layer.out * sizeof(double));
            }
            address += layer.out * sizeof(double);
        }
        for (size_t c = 0; c < 4; c++) {
            mNetworks[n].outputBias[c] = readDouble(base, kOutputBias[n][c]);
            mNetworks[n].exponent[c] = readDouble(base, kExponent[n][c]);
            mix(&mNetworks[n].outputBias[c], sizeof(double));
            mix(&mNetworks[n].exponent[c], sizeof(double));
        }
    }
    for (size_t p = 0; p < 3; p++) {
        memcpy(mTileWeights[p], base + kTileWeights[p], sizeof(mTileWeights[p]));
        mix(mTileWeights[p], sizeof(mTileWeights[p]));
    }
    for (int c = 0; c < 256; c++) {
        mCodeLight[c] = std::pow(static_cast<double>(c), 2.2);
    }
    if (hash != kExpectedHash) {
        LOG(ERROR) << "stock library differs from the known build (" << std::hex << hash
                   << std::dec << "), own leak model disabled";
        return false;
    }
    if (!parseGroup(unitCalibration, "panel_Info_cali", &mUnit[0], &mUnit[1]) ||
        !parseGroup(defaultCalibration, "panel_Info_cali_ori", &mDefault[0], &mDefault[1])) {
        LOG(ERROR) << "panel calibration missing, own leak model disabled";
        return false;
    }
    mReady = true;
    return true;
}

std::array<double, 4> StockLeak::predict(double bl, const double* screen) const {
    const Network& net = mNetworks[static_cast<int>(bl) > 900 ? 1 : 0];
    std::vector<double> x = {bl, screen[0] / 10000, screen[1] / 10000, screen[2] / 10000};
    for (size_t l = 0; l < 4; l++) {
        const Layer& layer = net.layers[l];
        std::vector<double> y(layer.out);
        for (size_t o = 0; o < layer.out; o++) {
            double sum = 0;
            for (size_t i = 0; i < layer.in; i++) {
                sum += layer.weights[i * layer.out + o] * x[i];
            }
            sum += l < 3 ? layer.bias[o] : net.outputBias[o];
            y[o] = std::max(0.0, sum);
        }
        x = std::move(y);
    }
    std::array<double, 4> out;
    for (size_t c = 0; c < 4; c++) {
        out[c] = std::pow(10.0, net.exponent[c] - x[c] / 100) - 1;
    }
    return out;
}

std::array<double, 4> StockLeak::ratio(int bl, bool blue) const {
    const Table& a = mUnit[blue];
    const Table& b = mDefault[blue];
    if (a.size() <= 1 || a.size() > b.size()) {
        return {1, 1, 1, 1};
    }
    double level = bl;
    size_t i = 0;
    for (size_t j = 1; j < a.size(); j++) {
        if (a[j - 1][0] < level && level <= a[j][0]) {
            i = j;
            break;
        }
    }
    if (i == 0) {
        i = a.size() - 1;
        level = a.back()[0];
    }
    const auto unit = interpolate(a, level, i);
    const auto def = interpolate(b, level, i);
    std::array<double, 4> out;
    for (size_t c = 0; c < 4; c++) {
        out[c] = unit[c] / def[c];
    }
    return out;
}

std::array<double, 3> StockLeak::screenSums(const uint8_t* buffer, int pitch) const {
// The library multiplies and adds separately; fused, the sums differ in the last bits
#pragma clang fp contract(off)
    std::array<double, 3> sums = {};
    for (int ty = 0; ty < 21; ty++) {
        for (int tx = 0; tx < 21; tx++) {
            for (int x = 0; x < 5; x++) {
                for (int y = 0; y < 5; y++) {
                    const uint8_t* px = buffer + 3 * (static_cast<size_t>(kTileY + 5 * ty + y) * pitch +
                                                      kTileX + 5 * tx + x);
                    for (size_t p = 0; p < 3; p++) {
                        sums[p] += mCodeLight[px[p]] * mTileWeights[p][ty][tx];
                    }
                }
            }
        }
    }
    return sums;
}

std::array<double, 4> StockLeak::leak(double bl, const double* screen) const {
    // Hue of the screen sums decides between the white and the blue tables
    double rgb[3];
    for (size_t i = 0; i < 3; i++) {
        rgb[i] = std::pow(screen[i] / 11025, 1 / 2.2);
    }
    const double v = std::max({rgb[0], rgb[1], rgb[2]});
    const double d = v - std::min({rgb[0], rgb[1], rgb[2]});
    double hue = -1;
    if (v != 0 && d / v > 0.5) {
        if (rgb[2] == v) {
            hue = (rgb[0] - rgb[1]) / d * 60 + 240;
        } else if (rgb[1] == v) {
            hue = (rgb[2] - rgb[0]) / d * 60 + 120;
        } else {
            hue = std::fmod((rgb[1] - rgb[2]) / d * 60, 360.0);
            if (hue < 0) {
                hue += 360;
            }
        }
    }
    const auto p = predict(bl, screen);
    const auto r = ratio(static_cast<int>(bl), hue >= 170 && hue < 295);
    std::array<double, 4> out;
    for (size_t c = 0; c < 4; c++) {
        out[c] = p[c] * r[c];
    }
    return out;
}

}  // namespace als
