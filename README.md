# libft8multi

libft8multi is a C++20 library for FT4 and FT8 on Linux. It takes UTC-aligned
mono audio at 12,000 samples per second, decodes and encodes WSJT-X-compatible
messages, and handles standard QSOs in both roles. It is an independent fork
of [libft8](https://github.com/dj0abr/libft8) with optional parallel FT4 and FT8 QSOs. The Qt test application
connects to a sound card and supports optional serial PTT.

## Build and run

```bash
git clone https://github.com/dj0abr/libft8multi.git
cd libft8multi
./build_ft8.sh
# Optional. Also build and test the audio examples and Qt application.
./build.sh
cp -n config.example.json config.json
```

`prepare.sh` installs the Debian or Ubuntu dependencies with apt and requires
administrator privileges. The build uses the bundled sources and requires no
separate WSJT-X download. `build_ft8.sh` builds the library, runs the tests,
and installs the headers, library, and CMake package in `build/install/`.
`build.sh` builds and tests the examples against the installed package.
Set `LIBFT8MULTI_BUILD_ROOT` to use a different build directory.

Set your callsign and Maidenhead locator in `config.json`. The values in
`config.example.json` are for the examples.

```bash
./build/examples/ft8-example
./build/examples/ft8-test-gui config.json
```

Select the input and output devices in the Qt test GUI and click **Audio
starten** (Start audio). The input opens at 48 kHz when supported. The adapter
uses antialiasing to resample the input to 12 kHz mono and converts transmit
audio to the output device's sample rate. The table shows the UTC slot time,
direction, SNR, time offset, audio frequency, callsigns, and message type.
SNR and DT are measured on receive.

Leave **Serielle PTT** (Serial PTT) empty to play transmit audio with simulated
PTT. To use a compatible serial PTT interface, enter its device path, such as
`/dev/ttyUSB0`, and select RTS or DTR. The GUI switches the line with Linux
`ioctl` and limits PTT duration using its own monotonic clock.

Select **TX freigeben** (Arm TX) to enable the **Automatik** (Automatic mode)
controls. **CQ- und Direktanrufe beantworten** (Answer CQ and direct calls)
accepts eligible CQ and direct calls up to the configured QSO limit. **Selbst CQ rufen** (Call CQ) calls CQ automatically.
With automatic mode off, **CQ rufen** (Call CQ) sends one CQ and returns to
receive. Double-click a recent decode, including a reply to your CQ, to use
its callsign and slot for a manual QSO.
**QSO abbrechen** (Abort QSO) stops audio, releases PTT, and switches off
automatic operation.

To test a timeout, select **Antworten der Gegenstation verwerfen** (Ignore
replies from the other station) and start a QSO. Received replies still appear
in the RX table, while the QSO controller ignores them. The checkbox is off
at startup.

Accurate slot timing requires the computer's clock to be synchronized to
UTC. Qt and the audio device buffer data. The GUI uses separate RX and TX
latency settings for timestamping and playback, both initially set to 30 ms.
Set them to match the audio setup used on the air. The displayed start time
is estimated from the latency setting. With serial PTT enabled, the radio
must have a PTT input compatible with the interface.

With TX armed, enter a message in **Freitext** (Free text) to queue it for the
next transmit slot. Messages can contain up to 13 characters drawn from
`A–Z`, `0–9`, spaces, and `+ - . / ?`. **Einmal senden** (Send once)
schedules a single transmission. This control is disabled during a QSO.
[Sending free text through the C++ API](INTEGRATION.md#send-free-text)

## Integrate with a C++ project

The [integration guide](INTEGRATION.md) covers CMake, audio and event
formats, and the interfaces for the radio adapter and GUI.

## Slot timing and QSOs

FT8 processes the available samples in stages at 11.808, 13.536, and
14.400 seconds into the slot. With `decode_depth: 1`, WSJT-X runs only the
final stage. FT4 decoding starts at 6.048 seconds. The library processes
decodes as they become available. The transmitter has its own WSJT-X state
so it can prepare a reply while decoding continues. If the transmission
cannot start in time, the library reports a missed slot. By default, the
maximum start delay is 180 ms for FT8 and 100 ms for FT4. Use these values as
a starting point when measuring your audio setup.

The standard QSO state machine sends an initial transmission and up to three
retries. It counts only transmissions confirmed by the radio adapter and
ends the QSO if the receive slot after the final attempt yields no reply.
Automatic operation can then start a new QSO. Parallel FT4 and FT8 use standard
messages for each station.

## Parallel FT4 and FT8

Set `"mode": "FT4"` or `"FT8"`, `"tx_hz": 1500` and `"max_parallel_qsos": 3` in
`config.json`. Use the automatic **Call CQ** mode to answer up to three
callers from the same receive slot. With fixed offsets, the audio offsets
are 1500, 1750 and 2000 Hz in FT4, or 1500, 1550 and 1600 Hz in FT8.
Set `"reply_on_rx_frequency": true` to answer each station on its own
rounded receive offset. Receive offsets must fit within the transmit range
and have at least 250 Hz of separation in FT4 or 50 Hz in FT8.
Each station keeps its offset until the QSO ends.

The default limit is one. The library accepts a maximum of three QSOs in
both modes. Set `parallel_max_tx_hz` to the highest usable tone start for the
radio, allowing room for the signal width. Its default is 4900 Hz. In parallel
mode, an offset above this limit wraps to 300 Hz and the grid continues upward
from there. The radio adapter checks that every stream fits its TX passband. The library combines transmissions for the same slot into
one 12 kHz mono audio buffer. FT8 leaves more time for the final RX pass
before sending the batch. Each QSO has its own reports, retries and log
entry. The audio sum uses a single scale factor to keep peaks within the
single-stream PCM limit. Weak signals have less power per stream and only
a single active QSO can use peer-specific AP decoding.

To try the three-station exchange without a radio or sound card, run this
test after building:

```bash
ctest --test-dir build/core -R qso-parallel --output-on-failure
```

## Logbook

Completed QSOs are saved to `libft8multi.adi` next to the configuration file.
When answering CQ automatically, libft8multi skips stations it has worked in
the past 72 hours. For a complete log entry, set the actual dial frequency
in **Dial-Frequenz (MHz)** (Dial frequency) in the GUI or set
`dial_frequency_hz` in the configuration. If `qrz_api_key` contains a QRZ
Logbook API key, libft8multi also uploads the entry.
[Logbook settings and events](INTEGRATION.md#adif-and-qrz-logbook)

## Nonstandard callsigns

FT4 and FT8 use the WSJT-X 77-bit message formats for nonstandard callsigns
such as `YW18FIFA` and compound callsigns such as `PJ4/K1ABC`. Enter the
callsign without angle brackets in the JSON configuration or when calling
a station manually.

A CQ from a station with a nonstandard callsign includes the full callsign.
Signal reports can carry the nonstandard callsign as a hash, as in
`W9XYZ <YW18FIFA> R-12`. A station can send its full
nonstandard callsign when answering CQ or closing a QSO, for example in
`<W9XYZ> YW18FIFA RR73`. Angle brackets mark the callsign sent as a hash.
The message format omits the grid locator from CQ calls with a nonstandard
callsign.

The WSJT-X callsign table learns full callsigns as they are received.
The decoder also uses your own
callsign and the selected QSO partner as context. An unknown hash appears
as `<...>` in the message text. An automatic reply requires a resolved
callsign. A standard QSO with a nonstandard callsign requires the other
station to use a standard callsign.
[WSJT-X User Guide](https://wsjtx.github.io/wsjtx/guide-full.html#COMP-CALL)

## Tests and upstream sources

```bash
./build/examples/ft8-example --self-test tests/data
./build/examples/ft8-example --wav FT4 tests/data/ft4.wav
./build/examples/ft8-example --encode FT8 "CQ K1ABC FN42" /tmp/260101_120000.wav
```

The tests cover both WSJT-X recordings, FT4 and FT8 codec loopback, QSOs
in both roles with a simulated radio, replies in the very next slot,
cancellation, three retries, Qt startup without a display, and 48 kHz
resampling. The QSO tests also exercise nonstandard callsigns and check
that receiving the full callsign resolves unknown 12-bit and 22-bit hashes.
The parallel test decodes the mixed output and verifies independent retries,
three ADIF entries, the configured capacity, and cancellation of the batch.
The example application links against the installed CMake package.

The codec sources come from [WSJT-X v3.0.2](https://github.com/WSJTX/wsjtx/tree/ccdfaf3c1c109010d15399674ce278167cfde848).
[UPSTREAM.json](vendor/wsjtx/UPSTREAM.json) lists source paths and checksums.
[cmake/Wsjtx.cmake](cmake/Wsjtx.cmake) generates the adapted copies in the
build directory. The bundled sources, library, and examples are licensed
under the [GPLv3](COPYING).
