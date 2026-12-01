// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <libft8multi/libft8multi.hpp>

#include <QAudioDeviceInfo>
#include <QByteArray>
#include <QString>

#include <functional>
#include <memory>

class PcmCapture {
public:
    PcmCapture(int rate, int channels);
    ~PcmCapture();
    std::vector<ft8multi::Sample> convert(std::span<const std::int16_t> interleaved);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

QByteArray playback_pcm(std::span<const ft8multi::Sample> samples, int rate, int channels);

struct AudioSettings {
    int capture_latency_ms = 30;
    int playback_latency_ms = 30;
    QString ptt_path;
    bool ptt_on_dtr = false;
};

class Soundcard {
public:
    Soundcard(ft8multi::Transceiver& engine, std::function<void(QString)> display);
    ~Soundcard();
    void start(QAudioDeviceInfo input, QAudioDeviceInfo output, AudioSettings settings);
    void stop();
    void poll();
    bool running() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

