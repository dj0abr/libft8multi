// SPDX-License-Identifier: GPL-3.0-only
#include "soundcard.hpp"

#include <QAudioInput>
#include <QAudioOutput>
#include <QFile>
#include <QIODevice>
#include <QtEndian>
#include <samplerate.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <stdexcept>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace {
using namespace std::chrono;
using namespace std::chrono_literals;

ft8multi::Sample quantize(float value)
{
    return static_cast<ft8multi::Sample>(std::lrint(std::clamp(value * 32768.f, -32768.f, 32767.f)));
}

QAudioFormat pcm_format(const QAudioDeviceInfo& device)
{
    const auto preferred = device.preferredFormat();
    for (int rate : {48000, preferred.sampleRate(), 44100, 12000, 96000, 32000}) {
        for (int channels : {1, preferred.channelCount(), 2}) {
            QAudioFormat format;
            format.setCodec("audio/pcm");
            format.setSampleRate(rate);
            format.setChannelCount(channels);
            format.setSampleSize(16);
            format.setSampleType(QAudioFormat::SignedInt);
            format.setByteOrder(QAudioFormat::LittleEndian);
            if (rate > 0 && channels > 0 && device.isFormatSupported(format)) return format;
        }
    }
    throw std::runtime_error("Soundkarte unterstützt kein geeignetes PCM16-Format");
}

// A separate monotonic deadline releases serial PTT even when Qt or the
// RX/TX scheduler stalls. Empty path selects the audio-only test adapter.
class Ptt {
public:
    Ptt() : watchdog([this](std::stop_token stop) {
        std::unique_lock lock(mutex);
        std::stop_callback wake_on_stop(stop, [this] { changed.notify_all(); });
        while (!stop.stop_requested()) {
            if (!keyed) {
                changed.wait(lock, [&] { return keyed || stop.stop_requested(); });
            } else if (steady_clock::now() >= deadline) {
                release_locked();
            } else {
                changed.wait_until(lock, deadline);
            }
        }
    }) {}

    ~Ptt()
    {
        close_port();
        watchdog.request_stop();
        changed.notify_all();
    }

    void configure(const QString& path, bool dtr)
    {
        close_port();
        if (path.isEmpty()) return;
        std::lock_guard lock(mutex);
        const auto name = QFile::encodeName(path);
        simulated = false;
        fd = ::open(name.constData(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        line = dtr ? TIOCM_DTR : TIOCM_RTS;
        termios settings{};
        if (fd >= 0 && ::tcgetattr(fd, &settings) == 0) {
            settings.c_cflag = (settings.c_cflag | CLOCAL | HUPCL) & ~CRTSCTS;
            if (::tcsetattr(fd, TCSANOW, &settings) == 0 && ::ioctl(fd, TIOCMBIC, &line) == 0) return;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        throw std::runtime_error("Serielle PTT konnte nicht geöffnet oder deaktiviert werden");
    }

    bool key(ft8multi::Time until)
    {
        std::lock_guard lock(mutex);
        const auto remaining = until - ft8multi::Time::clock::now();
        if (keyed || remaining <= 0ms || (!simulated && fd < 0)) return false;
        if (fd >= 0 && ::ioctl(fd, TIOCMBIS, &line) != 0) return false;
        keyed = true;
        deadline = steady_clock::now() + remaining;
        changed.notify_all();
        return true;
    }

    bool active()
    {
        std::lock_guard lock(mutex);
        return keyed;
    }

    bool release()
    {
        std::lock_guard lock(mutex);
        return release_locked();
    }

    void close_port()
    {
        std::lock_guard lock(mutex);
        release_locked();
        if (fd >= 0) ::close(fd);
        fd = -1;
        simulated = true;
    }

private:
    bool release_locked()
    {
        const bool success = fd < 0 || ::ioctl(fd, TIOCMBIC, &line) == 0;
        if (!success) {
            ::close(fd);
            fd = -1;
        }
        keyed = false;
        changed.notify_all();
        return success;
    }

    std::mutex mutex;
    std::condition_variable changed;
    int fd = -1;
    int line = TIOCM_RTS;
    bool keyed = false;
    bool simulated = true;
    steady_clock::time_point deadline{};
    std::jthread watchdog;
};
} // namespace

struct PcmCapture::Impl {
    int channels;
    double ratio;
    SRC_STATE* resampler = nullptr;

    Impl(int rate, int count) : channels(count), ratio(static_cast<double>(ft8multi::sample_rate) / rate)
    {
        if (rate <= 0 || channels <= 0 || !src_is_valid_ratio(ratio))
            throw std::invalid_argument("Unsupported soundcard format");
        if (rate != ft8multi::sample_rate) {
            int error = 0;
            resampler = src_new(SRC_SINC_MEDIUM_QUALITY, 1, &error);
            if (!resampler) throw std::runtime_error(src_strerror(error));
        }
    }

    ~Impl() { if (resampler) src_delete(resampler); }
};

PcmCapture::PcmCapture(int rate, int channels) : impl_(std::make_unique<Impl>(rate, channels)) {}
PcmCapture::~PcmCapture() = default;

std::vector<ft8multi::Sample> PcmCapture::convert(std::span<const std::int16_t> interleaved)
{
    const auto channels = static_cast<std::size_t>(impl_->channels);
    if (interleaved.size() % channels != 0) throw std::invalid_argument("Partial PCM frame");
    if (interleaved.empty()) return {};
    std::vector<float> mono(interleaved.size() / channels);
    for (std::size_t i = 0; i < mono.size(); ++i) {
        double sum = 0;
        for (std::size_t channel = 0; channel < channels; ++channel)
            sum += interleaved[i * channels + channel];
        mono[i] = static_cast<float>(sum / (32768. * channels));
    }

    if (impl_->resampler) {
        std::vector<float> downsampled(static_cast<std::size_t>(std::ceil(mono.size() * impl_->ratio)) + 256);
        SRC_DATA data{};
        data.data_in = mono.data();
        data.input_frames = static_cast<long>(mono.size());
        data.data_out = downsampled.data();
        data.output_frames = static_cast<long>(downsampled.size());
        data.src_ratio = impl_->ratio;
        const auto error = src_process(impl_->resampler, &data);
        if (error) throw std::runtime_error(src_strerror(error));
        if (data.input_frames_used != data.input_frames) throw std::runtime_error("Resampler input overflow");
        downsampled.resize(data.output_frames_gen);
        mono.swap(downsampled);
    }

    std::vector<ft8multi::Sample> pcm(mono.size());
    std::transform(mono.begin(), mono.end(), pcm.begin(), quantize);
    return pcm;
}

QByteArray playback_pcm(std::span<const ft8multi::Sample> samples, int rate, int channels)
{
    if (rate <= 0 || channels <= 0) throw std::invalid_argument("Unsupported output format");
    if (samples.empty()) return {};
    std::vector<float> mono(samples.size());
    std::transform(samples.begin(), samples.end(), mono.begin(),
                   [](ft8multi::Sample value) { return value / 32768.f; });
    if (rate != ft8multi::sample_rate) {
        auto ratio = static_cast<double>(rate) / ft8multi::sample_rate;
        std::vector<float> upsampled(static_cast<std::size_t>(std::ceil(mono.size() * ratio)) + 64);
        SRC_DATA data{};
        data.data_in = mono.data();
        data.input_frames = static_cast<long>(mono.size());
        data.data_out = upsampled.data();
        data.output_frames = static_cast<long>(upsampled.size());
        data.src_ratio = ratio;
        data.end_of_input = 1;
        const auto error = src_simple(&data, SRC_SINC_MEDIUM_QUALITY, 1);
        if (error) throw std::runtime_error(src_strerror(error));
        upsampled.resize(data.output_frames_gen);
        mono.swap(upsampled);
    }
    QByteArray bytes(static_cast<int>(mono.size() * channels * 2), Qt::Uninitialized);
    auto* output = bytes.data();
    for (float sample : mono) {
        const auto value = quantize(sample);
        for (int channel = 0; channel < channels; ++channel) {
            qToLittleEndian(value, output);
            output += sizeof(value);
        }
    }
    return bytes;
}

struct Soundcard::Impl {
    ft8multi::Transceiver& engine;
    std::function<void(QString)> display;
    AudioSettings settings;
    Ptt ptt;
    QAudioDeviceInfo output_device;
    QAudioFormat input_format;
    QAudioFormat output_format;
    std::unique_ptr<QAudioInput> input;
    std::unique_ptr<QAudioOutput> output;
    std::unique_ptr<PcmCapture> capture;
    QIODevice* capture_device = nullptr;
    QIODevice* playback_device = nullptr;
    QByteArray pending_input;
    QByteArray output_bytes;
    std::optional<std::int64_t> capture_index;
    std::optional<ft8multi::Playback> tx;
    qint64 bytes_written = 0;
    bool started = false;
    QString capture_error;

    Impl(ft8multi::Transceiver& codec, std::function<void(QString)> output_text)
        : engine(codec), display(std::move(output_text)) {}

    void receive()
    {
        if (!capture_device) return;
        pending_input += capture_device->readAll();
        const auto channels = input_format.channelCount();
        const int frame_bytes = channels * 2;
        const int size = pending_input.size() / frame_bytes * frame_bytes;
        if (size == 0) return;
        const auto now = ft8multi::Time::clock::now();
        const auto frames = size / frame_bytes;
        std::vector<std::int16_t> samples(size / 2);
        for (int i = 0; i < size / 2; ++i)
            samples[i] = qFromLittleEndian<std::int16_t>(pending_input.constData() + i * 2);
        pending_input.remove(0, size);
        try {
            const auto block_length = duration_cast<ft8multi::Time::duration>(
                duration<double>(static_cast<double>(frames) / input_format.sampleRate()));
            const auto estimated_adc = ft8multi::sample_index(now - block_length - milliseconds(settings.capture_latency_ms));
            if (!capture_index || std::llabs(estimated_adc - *capture_index) > ft8multi::sample_rate / 5) {
                capture = std::make_unique<PcmCapture>(input_format.sampleRate(), channels);
                capture_index = estimated_adc;
            }
            auto pcm = capture->convert(samples);
            if (!tx) {
                for (std::size_t first = 0; first < pcm.size(); first += ft8multi::sample_rate) {
                    auto chunk = std::span(pcm).subspan(first, std::min<std::size_t>(ft8multi::sample_rate, pcm.size() - first));
                    engine.submit_audio(*capture_index + static_cast<std::int64_t>(first), chunk);
                }
            }
            *capture_index += static_cast<std::int64_t>(pcm.size());
        } catch (const std::exception& e) {
            capture_error = QString::fromUtf8(e.what());
        }
    }

    bool end_tx(bool interrupt)
    {
        if (output) {
            if (interrupt) output->reset();
            else output->stop();
        }
        playback_device = nullptr;
        output.reset();
        output_bytes.clear();
        tx.reset();
        started = false;
        bytes_written = 0;
        const bool released = ptt.release();
        display(released ? QStringLiteral("PTT aus") : QStringLiteral("PTT-Fehler beim Freigeben"));
        return released;
    }

    void fail_tx(const QString& reason)
    {
        if (!tx) return;
        const auto id = tx->id;
        end_tx(true);
        engine.report_radio({id, ft8multi::RadioReport::Status::Failed, {}, reason.toStdString()});
    }

    void prepare(const ft8multi::Playback& plan)
    {
        if (!input || tx) {
            engine.report_radio({plan.id, ft8multi::RadioReport::Status::Failed, {}, "Soundcard is not ready"});
            return;
        }
        tx = plan;
        try {
            output_bytes = playback_pcm(plan.frame->samples, output_format.sampleRate(), output_format.channelCount());
            output = std::make_unique<QAudioOutput>(output_device, output_format);
            output->setBufferSize(output_format.bytesForDuration(25000));
            playback_device = output->start();
            if (!playback_device) throw std::runtime_error("Audioausgabe konnte nicht gestartet werden");
            if (!ptt.key(plan.ptt_deadline)) throw std::runtime_error("PTT konnte nicht eingeschaltet werden");
            display(settings.ptt_path.isEmpty() ? QStringLiteral("PTT an (Test)") : QStringLiteral("PTT an"));
        } catch (const std::exception& e) {
            fail_tx(QString::fromUtf8(e.what()));
        }
    }

    void play()
    {
        if (!tx) return;
        const auto now = ft8multi::Time::clock::now();
        const auto latency = milliseconds(settings.playback_latency_ms);
        if (now >= tx->ptt_deadline || !ptt.active()) {
            fail_tx(QStringLiteral("PTT-Zeitlimit erreicht"));
            return;
        }
        if (output->error() == QAudio::OpenError || output->error() == QAudio::IOError ||
            output->error() == QAudio::FatalError) {
            fail_tx(QStringLiteral("Audiowiedergabe unterbrochen"));
            return;
        }
        const auto first_audio = now + latency;
        if (!started) {
            if (first_audio < tx->audio_start) return;
            const auto prefix = ft8multi::playback_offset(*tx, first_audio);
            if (!prefix) {
                fail_tx(QStringLiteral("Audio konnte nicht innerhalb der Sendefrist starten"));
                return;
            }
            const auto frames = std::llround(static_cast<double>(*prefix) * output_format.sampleRate() / ft8multi::sample_rate);
            bytes_written = frames * output_format.bytesPerFrame();
        }
        if (bytes_written < output_bytes.size()) {
            const auto remaining = static_cast<qint64>(output_bytes.size()) - bytes_written;
            const auto available = static_cast<qint64>(std::max(0, output->bytesFree()));
            auto count = std::min(remaining, available);
            count -= count % output_format.bytesPerFrame();
            if (count == 0) return;
            const auto accepted = playback_device->write(output_bytes.constData() + bytes_written, count);
            if (accepted < 0 || accepted % output_format.bytesPerFrame() != 0) {
                fail_tx(QStringLiteral("Audio konnte nicht ausgegeben werden"));
                return;
            }
            bytes_written += accepted;
            if (!started && accepted > 0) {
                started = true;
                engine.report_radio({tx->id, ft8multi::RadioReport::Status::Started, first_audio, {}});
            }
        }
        if (started && bytes_written == output_bytes.size() && now >= tx->audio_end + latency &&
            output->state() == QAudio::IdleState) {
            const auto id = tx->id;
            const bool released = end_tx(false);
            engine.report_radio({id, released ? ft8multi::RadioReport::Status::Completed : ft8multi::RadioReport::Status::Failed,
                                 {}, released ? "" : "PTT release failed"});
        }
    }

    void stop()
    {
        if (tx) end_tx(true);
        if (input) input->stop();
        capture_device = nullptr;
        input.reset();
        capture.reset();
        pending_input.clear();
        capture_index.reset();
        capture_error.clear();
        ptt.close_port();
    }
};

Soundcard::Soundcard(ft8multi::Transceiver& engine, std::function<void(QString)> display)
    : impl_(std::make_unique<Impl>(engine, std::move(display))) {}
Soundcard::~Soundcard() { impl_->stop(); }

void Soundcard::start(QAudioDeviceInfo input, QAudioDeviceInfo output, AudioSettings settings)
{
    impl_->stop();
    if (input.isNull() || output.isNull()) throw std::runtime_error("Audio-Eingang und -Ausgang auswählen");
    impl_->input_format = pcm_format(input);
    impl_->output_format = pcm_format(output);
    impl_->output_device = std::move(output);
    impl_->settings = std::move(settings);
    try {
        impl_->ptt.configure(impl_->settings.ptt_path, impl_->settings.ptt_on_dtr);
        impl_->capture = std::make_unique<PcmCapture>(impl_->input_format.sampleRate(), impl_->input_format.channelCount());
        impl_->input = std::make_unique<QAudioInput>(input, impl_->input_format);
        impl_->input->setBufferSize(impl_->input_format.bytesForDuration(75000));
        impl_->capture_device = impl_->input->start();
        if (!impl_->capture_device) throw std::runtime_error("Soundkartenaufnahme konnte nicht gestartet werden");
        QObject::connect(impl_->capture_device, &QIODevice::readyRead, impl_->input.get(),
                         [this] { impl_->receive(); });
        impl_->display(QStringLiteral("Audio: %1 Hz → 12 000 Hz → %2 Hz")
            .arg(impl_->input_format.sampleRate()).arg(impl_->output_format.sampleRate()));
    } catch (...) {
        impl_->stop();
        throw;
    }
}

bool Soundcard::running() const { return impl_->input != nullptr; }

void Soundcard::stop() { impl_->stop(); }

void Soundcard::poll()
{
    for (const auto& action : impl_->engine.take_radio_actions()) {
        if (action.type == ft8multi::RadioAction::Type::Transmit) impl_->prepare(action.tx);
        else if (impl_->tx && impl_->tx->id == action.tx.id) impl_->end_tx(true);
    }
    if (impl_->input && (!impl_->capture_error.isEmpty() || impl_->input->error() == QAudio::OpenError ||
        impl_->input->error() == QAudio::IOError || impl_->input->error() == QAudio::FatalError)) {
        impl_->display(impl_->capture_error.isEmpty() ? QStringLiteral("Audioaufnahme unterbrochen") : impl_->capture_error);
        impl_->engine.command(ft8multi::Command{ft8multi::Command::Type::DisarmTx});
        impl_->stop();
        return;
    }
    impl_->play();
}

