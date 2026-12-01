// SPDX-License-Identifier: GPL-3.0-only
#include "soundcard.hpp"
#include <libft8multi/libft8multi.hpp>

#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <cmath>
#include <iostream>
#include <utility>

namespace {
QString state_text(ft8multi::State state)
{
    switch (state) {
    case ft8multi::State::Receiving: return QStringLiteral("Empfang");
    case ft8multi::State::CallingCQ: return QStringLiteral("CQ");
    case ft8multi::State::WaitingForReport: return QStringLiteral("Warte auf Rapport");
    case ft8multi::State::WaitingForRogerReport: return QStringLiteral("Warte auf R+Rapport");
    case ft8multi::State::WaitingForAcknowledgment: return QStringLiteral("Warte auf Bestätigung");
    case ft8multi::State::Closing: return QStringLiteral("QSO-Abschluss");
    case ft8multi::State::SendingFreeText: return QStringLiteral("Freitext-Sendung");
    }
    return {};
}

QString kind_text(const ft8multi::Message& message)
{
    const auto value = QString::fromStdString(message.value);
    switch (message.kind) {
    case ft8multi::Kind::Text: return QStringLiteral("Text");
    case ft8multi::Kind::Calls: return QStringLiteral("Rufzeichen");
    case ft8multi::Kind::CQ: return value.isEmpty() ? QStringLiteral("CQ") : "CQ " + value;
    case ft8multi::Kind::Locator: return QStringLiteral("Locator ") + value;
    case ft8multi::Kind::Report: return QStringLiteral("Rapport ") + value;
    case ft8multi::Kind::RogerReport: return QStringLiteral("R+Rapport ") + value;
    case ft8multi::Kind::RRR:
    case ft8multi::Kind::RR73:
    case ft8multi::Kind::SignOff: return value;
    }
    return {};
}

QString utc_text(ft8multi::Time utc)
{
    const auto ms = std::chrono::floor<std::chrono::milliseconds>(utc.time_since_epoch()).count();
    return QDateTime::fromMSecsSinceEpoch(ms, Qt::UTC).toString(QStringLiteral("HH:mm:ss.zzz"));
}

struct Window : QWidget {
    const ft8multi::Config config;
    ft8multi::Transceiver engine;
    QComboBox input_list;
    QComboBox output_list;
    QComboBox mode;
    QRadioButton auto_off{QStringLiteral("Aus")};
    QRadioButton auto_cq{QStringLiteral("Selbst CQ rufen")};
    QRadioButton auto_answer{QStringLiteral("CQ- und Direktanrufe beantworten")};
    QButtonGroup automation;
    QComboBox ptt_line;
    QSpinBox frequency;
    QDoubleSpinBox dial_frequency;
    QSpinBox capture_latency;
    QSpinBox playback_latency;
    QLineEdit serial;
    QLineEdit peer;
    QLineEdit free_text;
    ft8multi::State engine_state = ft8multi::State::Receiving;
    QCheckBox arm{QStringLiteral("TX freigeben")};
    QCheckBox ignore_qso_replies{QStringLiteral("Antworten der Gegenstation verwerfen")};
    QPushButton refresh{QStringLiteral("Aktualisieren")};
    QPushButton audio{QStringLiteral("Audio starten")};
    QPushButton cq{QStringLiteral("CQ rufen")};
    QPushButton qso{QStringLiteral("QSO starten")};
    QPushButton abort{QStringLiteral("QSO abbrechen")};
    QPushButton send_text{QStringLiteral("Einmal senden")};
    QLabel status;
    QLabel radio_status;
    QLabel notice;
    QTableWidget table{0, 9};
    QTimer poller;
    Soundcard soundcard;
    QList<QAudioDeviceInfo> inputs;
    QList<QAudioDeviceInfo> outputs;
    std::vector<std::optional<ft8multi::Decode>> rows;

    explicit Window(ft8multi::Config value)
        : config(std::move(value)), engine(config),
          soundcard(engine, [this](QString text) { radio_status.setText(std::move(text)); })
    {
        setWindowTitle(QStringLiteral("libft8multi – %1 %2")
            .arg(QString::fromStdString(config.callsign), QString::fromStdString(config.locator)));
        resize(1030, 620);
        auto* controls = new QFormLayout;
        controls->addRow(QStringLiteral("Audio-Eingang"), &input_list);
        controls->addRow(QStringLiteral("Audio-Ausgang"), &output_list);
        auto* device_buttons = new QHBoxLayout;
        device_buttons->addWidget(&refresh);
        device_buttons->addWidget(&audio);
        controls->addRow(device_buttons);

        serial.setPlaceholderText(QStringLiteral("Leer = PTT simulieren"));
        ptt_line.addItems({"RTS", "DTR"});
        auto* ptt = new QHBoxLayout;
        ptt->addWidget(&serial);
        ptt->addWidget(&ptt_line);
        controls->addRow(QStringLiteral("Serielle PTT"), ptt);
        capture_latency.setRange(0, 300);
        playback_latency.setRange(0, 300);
        capture_latency.setValue(30);
        playback_latency.setValue(30);
        capture_latency.setSuffix(" ms");
        playback_latency.setSuffix(" ms");
        auto* latencies = new QHBoxLayout;
        latencies->addWidget(new QLabel(QStringLiteral("RX")));
        latencies->addWidget(&capture_latency);
        latencies->addWidget(new QLabel(QStringLiteral("TX")));
        latencies->addWidget(&playback_latency);
        latencies->addStretch();
        controls->addRow(QStringLiteral("Audio-Latenz"), latencies);

        mode.addItems({"FT8", "FT4"});
        mode.setCurrentIndex(config.mode == ft8multi::Mode::FT4);
        frequency.setRange(200, 4900);
        frequency.setValue(config.tx_hz);
        frequency.setSuffix(" Hz");
        auto* tuning = new QHBoxLayout;
        tuning->addWidget(&mode);
        tuning->addWidget(&frequency);
        tuning->addWidget(&arm);
        controls->addRow(QStringLiteral("Betrieb"), tuning);
        dial_frequency.setDecimals(6);
        dial_frequency.setRange(0, 7500000);
        dial_frequency.setSingleStep(0.001);
        dial_frequency.setSpecialValueText(QStringLiteral("Unbekannt"));
        dial_frequency.setValue(config.dial_frequency_hz / 1000000.0);
        dial_frequency.setKeyboardTracking(false);
        dial_frequency.setToolTip(QStringLiteral("Tatsächliche Dial-Frequenz des Funkgeräts für ADIF und QRZ."));
        controls->addRow(QStringLiteral("Dial-Frequenz (MHz)"), &dial_frequency);

        automation.addButton(&auto_off, static_cast<int>(ft8multi::AutoMode::Off));
        automation.addButton(&auto_cq, static_cast<int>(ft8multi::AutoMode::CallCQ));
        automation.addButton(&auto_answer, static_cast<int>(ft8multi::AutoMode::AnswerCQ));
        auto_off.setChecked(true);
        auto_answer.setToolTip(QStringLiteral("Beantwortet CQ-Rufe und direkte Anrufe an das eigene Rufzeichen."));
        auto* auto_controls = new QHBoxLayout;
        auto_controls->addWidget(&auto_off);
        auto_controls->addWidget(&auto_cq);
        auto_controls->addWidget(&auto_answer);
        auto_controls->addStretch();
        controls->addRow(QStringLiteral("Automatik"), auto_controls);
        ignore_qso_replies.setToolTip(QStringLiteral("Empfangene Antworten bleiben sichtbar und werden im laufenden QSO ignoriert."));
        controls->addRow(QStringLiteral("Timeout-Test"), &ignore_qso_replies);

        peer.setPlaceholderText(QStringLiteral("Rufzeichen"));
        auto* buttons = new QHBoxLayout;
        buttons->addWidget(&cq);
        buttons->addWidget(&peer);
        buttons->addWidget(&qso);
        buttons->addWidget(&abort);
        controls->addRow(buttons);

        free_text.setPlaceholderText(QStringLiteral("Max. 13 Zeichen"));
        auto* free_text_row = new QHBoxLayout;
        free_text_row->addWidget(&free_text);
        free_text_row->addWidget(&send_text);
        controls->addRow(QStringLiteral("Freitext"), free_text_row);

        table.setHorizontalHeaderLabels({QStringLiteral("UTC"), QStringLiteral("Richtung"), QStringLiteral("dB"),
            QStringLiteral("DT (s)"), QStringLiteral("Audio (Hz)"), QStringLiteral("Ziel"), QStringLiteral("Quelle"),
            QStringLiteral("Status"), QStringLiteral("Nachricht")});
        table.setEditTriggers(QAbstractItemView::NoEditTriggers);
        table.setSelectionBehavior(QAbstractItemView::SelectRows);
        table.horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        table.horizontalHeader()->setStretchLastSection(true);
        table.verticalHeader()->setVisible(false);

        auto* layout = new QVBoxLayout(this);
        layout->addLayout(controls);
        layout->addWidget(&status);
        layout->addWidget(&radio_status);
        layout->addWidget(&notice);
        layout->addWidget(&table);
        status.setText(QStringLiteral("Empfang"));
        radio_status.setText(QStringLiteral("Audio gestoppt"));

        connect(&refresh, &QPushButton::clicked, this, [this] { list_devices(); });
        connect(&audio, &QPushButton::clicked, this, [this] { switch_audio(); });
        connect(&arm, &QCheckBox::toggled, this, [this](bool enabled) {
            enqueue(ft8multi::Command{enabled ? ft8multi::Command::Type::ArmTx : ft8multi::Command::Type::DisarmTx});
            refresh_buttons();
        });
        connect(&mode, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
            ft8multi::Command cmd{ft8multi::Command::Type::SetMode};
            cmd.mode = index == 1 ? ft8multi::Mode::FT4 : ft8multi::Mode::FT8;
            enqueue(std::move(cmd));
        });
        connect(&frequency, qOverload<int>(&QSpinBox::valueChanged), this, [this](int value) {
            ft8multi::Command cmd{ft8multi::Command::Type::SetTxFrequency};
            cmd.tx_hz = value;
            enqueue(std::move(cmd));
        });
        connect(&dial_frequency, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this](double mhz) {
            ft8multi::Command cmd{ft8multi::Command::Type::SetDialFrequency};
            cmd.dial_frequency_hz = std::llround(mhz * 1000000.0);
            enqueue(std::move(cmd));
        });
        connect(&automation, &QButtonGroup::idClicked, this, [this](int id) {
            ft8multi::Command cmd{ft8multi::Command::Type::SetAuto};
            cmd.automatic = static_cast<ft8multi::AutoMode>(id);
            enqueue(std::move(cmd));
        });
        connect(&ignore_qso_replies, &QCheckBox::toggled, this, [this](bool ignore) {
            engine.set_ignore_qso_replies(ignore);
        });
        connect(&cq, &QPushButton::clicked, this, [this] { enqueue(ft8multi::Command{ft8multi::Command::Type::CallCQ}); });
        connect(&abort, &QPushButton::clicked, this, [this] { enqueue(ft8multi::Command{ft8multi::Command::Type::Abort}); });
        connect(&qso, &QPushButton::clicked, this, [this] { start_qso(std::nullopt); });
        connect(&peer, &QLineEdit::returnPressed, this, [this] { if (qso.isEnabled()) start_qso(std::nullopt); });
        connect(&free_text, &QLineEdit::textChanged, this, [this] { refresh_buttons(); });
        connect(&free_text, &QLineEdit::returnPressed, &send_text, &QPushButton::click);
        connect(&send_text, &QPushButton::clicked, this, [this] {
            if (!engine.send_free_text(free_text.text().toStdString()))
                notice.setText(QStringLiteral("Freitext konnte nicht eingereiht werden"));
        });
        connect(&table, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
            if (qso.isEnabled() && rows.at(row) && !rows.at(row)->message.source.empty())
                start_qso(rows.at(row));
        });
        list_devices();
        refresh_buttons();
        connect(&poller, &QTimer::timeout, this, [this] { poll(); });
        poller.setTimerType(Qt::PreciseTimer);
        poller.start(5);
    }

    ~Window() override
    {
        poller.stop();
        engine.stop();
        soundcard.poll();
        soundcard.stop();
    }

    void list_devices()
    {
        inputs = QAudioDeviceInfo::availableDevices(QAudio::AudioInput);
        outputs = QAudioDeviceInfo::availableDevices(QAudio::AudioOutput);
        input_list.clear();
        output_list.clear();
        for (const auto& item : inputs) input_list.addItem(item.deviceName());
        for (const auto& item : outputs) output_list.addItem(item.deviceName());
        input_list.setCurrentIndex(std::max(0, inputs.indexOf(QAudioDeviceInfo::defaultInputDevice())));
        output_list.setCurrentIndex(std::max(0, outputs.indexOf(QAudioDeviceInfo::defaultOutputDevice())));
        refresh_buttons();
    }

    void switch_audio()
    {
        if (soundcard.running()) {
            arm.setChecked(false);
            soundcard.stop();
            radio_status.setText(QStringLiteral("Audio gestoppt"));
        } else {
            try {
                soundcard.start(inputs.value(input_list.currentIndex()), outputs.value(output_list.currentIndex()),
                    {capture_latency.value(), playback_latency.value(), serial.text().trimmed(), ptt_line.currentIndex() == 1});
            } catch (const std::exception& error) {
                notice.setText(QString::fromUtf8(error.what()));
            }
        }
        refresh_buttons();
    }

    void refresh_buttons()
    {
        const bool running = soundcard.running();
        const bool active = running && arm.isChecked();
        audio.setText(running ? QStringLiteral("Audio stoppen") : QStringLiteral("Audio starten"));
        audio.setEnabled(running || (!inputs.isEmpty() && !outputs.isEmpty()));
        refresh.setEnabled(!running);
        input_list.setEnabled(!running);
        output_list.setEnabled(!running);
        serial.setEnabled(!running);
        ptt_line.setEnabled(!running);
        capture_latency.setEnabled(!running);
        playback_latency.setEnabled(!running);
        arm.setEnabled(running);
        cq.setEnabled(active);
        qso.setEnabled(active);
        send_text.setEnabled(active && engine_state == ft8multi::State::Receiving && !free_text.text().trimmed().isEmpty());
        abort.setText(engine_state == ft8multi::State::SendingFreeText ? QStringLiteral("Freitext abbrechen")
                                                                 : QStringLiteral("QSO abbrechen"));
        for (auto* button : automation.buttons()) button->setEnabled(active);
        abort.setEnabled(running);
    }

    void enqueue(ft8multi::Command command)
    {
        if (!engine.command(std::move(command))) notice.setText(QStringLiteral("Kommando konnte nicht angenommen werden"));
    }

    void start_qso(std::optional<ft8multi::Decode> selected)
    {
        ft8multi::Command cmd{ft8multi::Command::Type::StartQso};
        if (selected) peer.setText(QString::fromStdString(selected->message.source));
        cmd.peer = peer.text().trimmed().toStdString();
        cmd.selected = std::move(selected);
        enqueue(std::move(cmd));
    }

    void add_row(const ft8multi::Event& event)
    {
        const auto* rx = event.rx ? &*event.rx : nullptr;
        const auto& message = rx ? rx->message : *event.tx;
        const auto row = table.rowCount();
        table.insertRow(row);
        rows.push_back(event.rx);
        const QString values[]{utc_text(event.utc), rx ? "RX" : "TX", rx ? QString::number(rx->snr_db) : QString(),
            rx ? QString::number(rx->dt_seconds, 'f', 2) : QString(),
            QString::number(event.frequency_hz, 'f', 0), QString::fromStdString(message.destination),
            QString::fromStdString(message.source), kind_text(message), QString::fromStdString(message.text)};
        for (int col = 0; col < table.columnCount(); ++col)
            table.setItem(row, col, new QTableWidgetItem(values[col]));
        if (event.audio_start) table.item(row, 0)->setToolTip(QStringLiteral("Geschätzter Audiostart %1 UTC").arg(utc_text(*event.audio_start)));
        if (table.rowCount() > 600) {
            table.removeRow(0);
            rows.erase(rows.begin());
        }
        table.scrollToBottom();
    }

    void poll()
    {
        soundcard.poll();
        for (const auto& event : engine.take_events()) {
            if (event.rx || event.tx) add_row(event);
            if (event.type == ft8multi::Event::Type::StateChanged) {
                const QSignalBlocker arm_signal(&arm);
                arm.setChecked(event.armed);
                engine_state = event.state;
                if (auto* button = automation.button(static_cast<int>(event.automatic))) button->setChecked(true);
                const auto selected_peer = QString::fromStdString(event.peer);
                const auto activity = event.state == ft8multi::State::Receiving &&
                    event.automatic == ft8multi::AutoMode::AnswerCQ
                    ? QStringLiteral("Warte auf CQ- und Direktanrufe") : state_text(event.state);
                status.setText(activity + (selected_peer.isEmpty() ? "" : " · " + selected_peer) +
                    (event.retries > 0 ? QStringLiteral(" · Wiederholung %1/3").arg(event.retries) : ""));
                frequency.setEnabled(event.state == ft8multi::State::Receiving);
                dial_frequency.setEnabled(event.state == ft8multi::State::Receiving);
                refresh_buttons();
            } else if (event.type != ft8multi::Event::Type::SlotMissed && !event.detail.empty()) {
                notice.setText(QString::fromStdString(event.detail));
            }
        }
        if (!soundcard.running() && arm.isEnabled()) refresh_buttons();
    }
};
} // namespace

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    try {
        const bool smoke = argc == 3 && std::string_view(argv[1]) == "--smoke-test";
        const std::filesystem::path path(smoke ? argv[2] : argc > 1 ? argv[1] : "config.json");
        Window window(ft8multi::Config::load(path));
        window.show();
        if (smoke) QTimer::singleShot(30, &app, &QApplication::quit);
        return app.exec();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

