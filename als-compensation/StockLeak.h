/*
 * Copyright (C) 2026 The Mysticle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace als {

// The panel counts the stock library predicts and subtracts from the raw
// channels: two networks split at backlight 900, scaled by the unit's panel
// calibration against the default one. The networks are read from the loaded
// library, which must be the exact build they were taken from.
class StockLeak {
  public:
    // base is the load address of the stock implementation library.
    bool init(const uint8_t* base, const char* unitCalibration, const char* defaultCalibration);
    bool ready() const { return mReady; }
    // C, R, G, B counts for backlight bl and the library's weighted screen sums.
    std::array<double, 4> leak(double bl, const double* screen) const;
    // The library's weighted screen sums of a capture, to recognise the image
    // it calculates with. buffer holds the whole panel in RGB888, pitch pixels
    // per row.
    std::array<double, 3> screenSums(const uint8_t* buffer, int pitch) const;

  private:
    struct Layer {
        size_t in, out;
        std::vector<double> weights;  // in x out, row-major
        std::vector<double> bias;     // empty for the output layer
    };
    struct Network {
        std::array<Layer, 4> layers;
        double outputBias[4];
        double exponent[4];
    };
    using Table = std::vector<std::array<double, 5>>;  // backlight, C, R, G, B

    std::array<double, 4> predict(double bl, const double* screen) const;
    std::array<double, 4> ratio(int bl, bool blue) const;

    bool mReady = false;
    Network mNetworks[2];
    Table mUnit[2], mDefault[2];  // white, blue
    double mTileWeights[3][21][21];
    double mCodeLight[256];
};

}  // namespace als
