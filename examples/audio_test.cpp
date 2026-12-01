// SPDX-License-Identifier: GPL-3.0-only
#include "soundcard.hpp"

#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <numbers>
#include <stdexcept>

int main()
try {
    constexpr int count = 48000;
    std::vector<std::int16_t> stereo(count * 2);
    for (int i = 0; i < count; ++i) {
        const auto phase = 2 * std::numbers::pi * i / count;
        stereo[2 * i] = static_cast<std::int16_t>(8000 * std::sin(1500 * phase) + 12000 * std::sin(9000 * phase));
        stereo[2 * i + 1] = stereo[2 * i];
    }
    PcmCapture input(count, 2);
    std::vector<ft8multi::Sample> downsampled;
    for (int i = 0; i < count; i += 480) {
        auto next = input.convert(std::span(stereo).subspan(i * 2, 960));
        downsampled.insert(downsampled.end(), next.begin(), next.end());
    }
    if (downsampled.size() < 11900 || downsampled.size() > 12000)
        throw std::runtime_error("Wrong sample rate");
    const auto amplitude = [&](int hz) {
        double real = 0;
        double imaginary = 0;
        for (int i = 1200; i < 10800; ++i) {
            const auto phase = 2 * std::numbers::pi * hz * i / 12000;
            real += downsampled[i] * std::cos(phase);
            imaginary += downsampled[i] * std::sin(phase);
        }
        return 2 * std::hypot(real, imaginary) / 9600;
    };
    if (std::abs(amplitude(1500) - 8000) > 250 || amplitude(3000) > 150)
        throw std::runtime_error("Band-pass or alias rejection failed");
    const auto output = playback_pcm(std::span(downsampled).first(6000), 48000, 2);
    if (output.size() != 24000 * 4)
        throw std::runtime_error("Wrong TX sample count");
    for (int i = 0; i < output.size(); i += 4) {
        if (qFromLittleEndian<std::int16_t>(output.constData() + i) !=
            qFromLittleEndian<std::int16_t>(output.constData() + i + 2))
            throw std::runtime_error("Stereo channels differ");
    }
    std::cout << "48 kHz stereo → 12 kHz mono (with anti-aliasing) → 48 kHz stereo passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

