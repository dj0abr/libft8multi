# Integrating libft8multi into a C++ application

`libft8multi` is a C++20 library for FT4 and FT8 on Linux. Use `encode()` to
encode a message and `decode()` to decode a receive slot. `Transceiver`
adds slot scheduling, PTT requests, and automatic QSO sequencing. The
application provides the radio adapter.

## Installation and CMake

Run `./prepare.sh` from the libft8multi checkout if you need to install the build
dependencies. `./build_ft8.sh` installs the library in `build/install/`.
The installation includes `lib/libft8multi.so`, `include/libft8multi/libft8multi.hpp`,
and the CMake package. The test GUI requires Qt.

```cmake
cmake_minimum_required(VERSION 3.20)
project(my_app LANGUAGES CXX)

find_package(libft8multi CONFIG REQUIRED)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE libft8multi::libft8multi)
```

```bash
cmake -S . -B build -Dlibft8multi_ROOT=/path/to/libft8multi/build/install
cmake --build build
./build/my_app
```

This `main.cpp` generates FT8 transmit audio for a CQ call at an audio
frequency of 1,500 Hz. `frame.samples` contains the PCM data.

```cpp
#include <libft8multi/libft8multi.hpp>
#include <iostream>

int main()
{
    const auto frame = ft8multi::encode(ft8multi::Mode::FT8, "CQ K1ABC FN42", 1500);
    std::cout << frame.message.text << " · " << frame.samples.size() << " samples\n";
}
```

## Audio and configuration

| Input or output | Format |
| --- | --- |
| RX and TX audio | 12,000 samples per second, mono, signed PCM16 represented as `std::int16_t` values in memory. The adapter resamples in both directions to match the sound card. |
| Live RX | `submit_audio(ft8multi::sample_index(adc_utc), samples)`. `adc_utc` is the UTC capture time of the first sample. Each block contains 1 to 12,000 samples. The sample index continues across slots and gaps in the audio stream. |
| Offline RX | `decode(mode, samples, options, slot_utc)`. The block starts at the UTC slot boundary. A slot contains 90,000 samples in FT4 or 180,000 in FT8. Shorter blocks are padded with zeros. |
| Configuration | `ft8multi::Transceiver radio(ft8multi::Config::load("config.json"));` starts in receive mode. The JSON file must specify `callsign` and `locator`. Leave both empty for receive-only operation with the live decoder. FT TX requires both fields. The mode, RX search range, TX audio frequency, and PTT timings are optional. [Example configuration](config.example.json) |

UTC timestamps use `ft8multi::Time` (`std::chrono::system_clock::time_point`).
`sample_index()` and `sample_time()` convert between UTC and sample
positions relative to the Unix epoch. Live operation requires the computer's
clock to be synchronized to UTC.

## Commands and events

| Call | Usage |
| --- | --- |
| `command(Command{Type::ArmTx})` | Arm TX. `DisarmTx` disables TX and aborts all active QSOs. `Type` is `ft8multi::Command::Type`. |
| `CallCQ`, `StartQso`, `Abort` | Call CQ, call a specific station, or abort all active QSOs. With automatic mode off, `CallCQ` sends once and returns to receive. Use `StartQso` to select a reply. Set `peer` or provide a `Decode` in `selected`. For older decodes, `StartQso` starts a fresh call in a slot opposite to the selected station's slot. |
| `SetAuto` | Set `automatic` to `Off`, `CallCQ`, `AnswerCQ`, or `AnswerCQMin0Db`. Both answer modes respond to CQs and direct calls to your callsign. |
| `SetMode`, `SetTxFrequency` | Set `mode` or `tx_hz` to change the operating mode or TX audio frequency. Changing modes ends active QSOs. Change the audio frequency between QSOs. |
| `SetDialFrequency` | Set `dial_frequency_hz` to the actual RF dial frequency in Hz for the next QSO. Use `0` if the frequency is unknown. Optionally update `rx_dial_frequency_hz` in the same command. |
| `set_ignore_qso_replies(bool)` | Enable or disable timeout testing. RX events remain visible. |
| `set_decode_during_tx(bool)` | Enable RX decoding in local transmit slots on full-duplex radios. Keep submitting timestamped RX audio while transmitting. These results arrive as ordinary `Rx` events with SNR. Automatic QSO processing uses the receive slots. The option defaults to off. |
| `take_events()` | Read RX, TX, state changes, QSO completion, and errors. A `Finished` event reports the result in `outcome`, such as `Timeout`. `CommandRejected`, `SlotMissed`, and `Radio` events provide information in `detail`. |
| `take_events_with_timing()` | Drain the same events and read the latest TX timing snapshot. `audio_start` is the planned UTC audio start when `planned` is true, or the earliest possible start while waiting for a reply. The timing is absent during TX and when no transmission is pending. |

`command()` returns `true` when it queues a command. Read the events to
determine the result.

With `Config::reply_on_rx_frequency` enabled, a QSO started from a decode
uses the receive offset rounded to the nearest hertz. This also applies
when `StartQso` starts a fresh exchange from an older decode. Manual
selections outside the configured decode range are rejected and automatic
CQ answering skips those decodes. An outgoing CQ uses the first offset
from the configured TX grid.

| Data | Fields |
| --- | --- |
| RX or TX `Event` | `utc` is the UTC slot time. `mode` and `frequency_hz` give the mode and audio frequency in Hz. RX data is in `rx` and TX data is in `tx`. For TX, `audio_start` holds the start time reported by the adapter. |
| `StateChanged` | `active_qsos` lists the peer, state, TX offset and retries for each active contact. |
| `Decode` | `message`, `snr_db`, and `dt_seconds` (time offset in seconds). `sync`, `quality`, `ap`, and `pass` provide decoder diagnostics. |
| `Message` | `text` is the message text. `source` and `destination` contain callsigns, with `CQ` as a possible destination. `kind` identifies the message type. Depending on the type, `value` can hold a grid locator or signal report. An unknown hash appears as `<...>` in the text and leaves the corresponding callsign field empty. |

## Parallel FT4 and FT8

Set `Config::max_parallel_qsos` to an integer from one to three when constructing
the transceiver. The fixed TX offsets start at `tx_hz` and are spaced by
250 Hz in FT4 or 50 Hz in FT8. The first offset above
`Config::parallel_max_tx_hz` wraps to 300 Hz and the spacing continues from
there. Set the upper limit to leave room for the full signal in the radio's
transmit passband. `parallel_tx_offsets` returns the fixed assignment order.

With `reply_on_rx_frequency` enabled, each contact uses its own rounded
receive offset. The offset must fit within the decode range and the
parallel TX limit. Each active TX offset must have at least 250 Hz of
separation in FT4 or 50 Hz in FT8. Automatic answering skips candidates
that fail those checks. Manual selection reports the reason for rejection.
When no decode is available, a manual `StartQso` can use a free fixed
offset that satisfies the same separation. It can join existing contacts
when the TX parity matches. Each active contact keeps its TX offset until
the QSO ends.

`AutoMode::CallCQ` sends one CQ and accepts up to the configured number of
responders from its reply slot. Both automatic answer modes can fill
available QSO places while other contacts continue, provided the next TX slot
has their parity and the reply can still be scheduled. Multiple peers share a
single receive pass, with reply matching by callsign and receive offset.

`Playback::streams` lists the message and frequency of every stream in a
transmission. `frame->samples` is the summed PCM to play once with the
single playback ID. `frame->message` and `frequency_hz` describe the
first stream. Each transmitted message has its own `Tx` event and each
contact has its own `Finished` event, with its callsign in `peer`.

## Send free text

```cpp
radio.command(ft8multi::Command{ft8multi::Command::Type::ArmTx});
radio.send_free_text("TNX 73");
```

When TX is armed and the transmitter is idle, `send_free_text()` schedules
one transmission in the next available slot. FT4 and FT8 free-text messages
(type 0.0) support up to 13 characters drawn from `A–Z`, `0–9`, spaces,
and `+ - . / ?`. Lowercase letters are converted to uppercase. Leading and
trailing spaces are removed and internal spaces are preserved.
[FT4 and FT8 communication protocols](https://wsjt.sourceforge.io/FT4_FT8_QEX.pdf)

A return value of `true` means the command was queued. An ongoing QSO,
a pending transmission, or invalid text triggers `CommandRejected`.
The `FreeTextFinished` event reports the result of a scheduled transmission
in its `outcome` field. The radio adapter handles PTT and audio as for any
other transmission. Use `Abort` to cancel the request.

## Transmission requests and PTT

The radio adapter should drain `take_radio_actions()` every few milliseconds.
It receives audio and PTT requests through C++ data structures in the
same process.

1. On `Transmit`, assert PTT and play `tx.frame->samples` starting at
   `tx.audio_start`. The latest start time is `tx.latest_audio_start`.
   `tx.audio_end` marks the end of the waveform. If playback starts late,
   `playback_offset(tx, first_dac_utc)` gives the number of samples to skip.
   An empty result means the start time is outside the transmit window.
2. Use `report_radio()` with the same `tx.id` to report `Started` and the
   estimated or measured UTC playback time of the first sample. Report
   `Completed` after playback and PTT release. Report `Failed` with
   `detail` if an error occurs or the transmit window expires.
3. On `Cancel`, stop audio for the corresponding ID, discard buffered
   samples, and release PTT. The adapter monitors `tx.ptt_deadline` and
   releases PTT by that deadline.

## ADIF and QRZ Logbook

```json
{
  "callsign": "K1ABC",
  "locator": "FN42",
  "adif_log_path": "libft8multi.adi",
  "dial_frequency_hz": 14074000,
  "qrz_api_key": ""
}
```

Each completed QSO gets an ADIF entry with the UTC time, callsign, mode, and
any available signal reports and grid locator. libft8multi records FT8 as
`MODE=FT8` and FT4 as `MODE=MFSK` with `SUBMODE=FT4`. It uses the dial
frequency to set `FREQ` in MHz and determine `BAND`. For a complete logbook
import, set the actual dial frequency in the JSON file, in the GUI, or with
`SetDialFrequency`. By default, `libft8multi.adi` sits next to the JSON file.
`Config::load()` resolves relative log paths from the JSON file's directory.
If you construct `Config` directly, relative paths are resolved from the
working directory. [ADIF specification](https://adif.org/318/ADIF_318.htm)

For satellite contacts, use the uplink as `dial_frequency_hz` and the downlink
as `rx_dial_frequency_hz`. These frequencies and their bands are written as
`FREQ`, `BAND`, `FREQ_RX` and `BAND_RX`. Both are captured when a QSO begins.
Set `prop_mode` to `SAT` and `sat_name` to the ADIF satellite name, for example
`QO-100`. The same record is used for the local log and QRZ upload.
An empty `adif_log_path` disables file logging and QRZ.

For CQ calls, `AutoMode::AnswerCQ` skips full callsigns that have a
completed QSO in the same log within the past **72 hours**. This filter
applies across bands and modes. libft8multi reads existing ADIF entries on
startup. Automatic operation still answers direct calls to your callsign
within the 72-hour window. The configured QSO limit applies to eligible
calls. Live CQ decodes with a resolved call carry the same decision in
`worked_recently` when file logging is enabled. `AutoMode::AnswerCQMin0Db`
requires a received SNR of at least 0 dB and checks the same 72-hour history
for both CQs and direct calls when selecting a new contact. Decoding,
existing contacts, and manual `StartQso` selections continue as usual.

When `qrz_api_key` contains a QRZ Logbook API key and the dial frequency
falls within an ADIF band, libft8multi uploads the entry over HTTPS after saving
it locally. QRZ requires an eligible subscription for API uploads. If an
upload fails, the entry remains in the ADIF log and can be imported later.
[QRZ Logbook API](https://www.qrz.com/docs/logbook/QRZLogbookAPI.html)

`take_events()` returns `LogSaved`, `LogError`, `QrzUploaded`, or
`QrzError` with the callsign in `peer` and the result in `detail`.
`Finished` reports QSO completion.

## Threads and shutdown

- Multiple threads can submit RX blocks, commands, and radio reports.
  `submit_audio()` copies the samples. The input queues have bounded
  capacity and return `false` when a submission is rejected. Submit from
  a worker thread if your audio callback must remain non-blocking.
- Use `reset_receive(request_id)` at RF or stream discontinuities. The scheduler
  publishes `ReceiveReset` with that ID before decoding new audio. Tagged commands
  publish `CommandApplied` or `CommandRejected` with their request ID.
- Use one consumer per queue. `take_events()` and `take_radio_actions()`
  drain their respective queues.
- WSJT-X receiver state is shared within a process. Use separate processes
  for independent receivers running in parallel. Run offline `decode()`
  outside live reception because both operations use the same decoder.
- ADIF logging and QRZ uploads run in the background. `radio.stop()` stops
  slot scheduling. Then retrieve the `Cancel` request and shut down the
  radio adapter. Pending logbook operations finish when the `Transceiver`
  is destroyed.

[API header](include/libft8multi/libft8multi.hpp) · [Audio and PTT in the Qt example](examples/soundcard.cpp) · [GPLv3](COPYING)
