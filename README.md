# mod_openai_realtime

![Build](https://github.com/VoiSmart/mod_openai_realtime/actions/workflows/build.yml/badge.svg?branch=main)
![Tests](https://github.com/VoiSmart/mod_openai_realtime/actions/workflows/tests.yml/badge.svg?branch=main)
![Code-Checks](https://github.com/VoiSmart/mod_openai_realtime/actions/workflows/code-checks.yml/badge.svg?branch=main)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue?style=flat)](LICENSE)

**mod_openai_realtime** streams PCM16 audio between a FreeSWITCH channel and one or more OpenAI Realtime, GPT-Live or compatible WebSocket endpoints.

> [!WARNING]
> This is a standalone fork of `mod_audio_stream`, not affiliated with the original project.
> Legacy naming (`mod_openai_audio_stream`) is retained for backward compatibility but will be updated in a future major release.

The module is based on [mod_audio_stream](https://github.com/amigniter/mod_audio_stream) and uses [IXWebSocket](https://machinezone.github.io/IXWebSocket/). Standard mode follows OpenAI Realtime JSON events; raw mode provides binary PCM16 transport for custom backends.

## Important Notes

- Configure official [OpenAI Realtime](https://developers.openai.com/api/reference/resources/realtime/client-events) sessions for PCM audio (`audio/pcm`, 24 kHz). The module transports little-endian PCM16 and resamples playback to the channel write codec.
- Specify the OpenAI Realtime model in the URI. Both stream directions default to `24k`, so the basic command is `uuid_openai_audio_stream ${uuid} start wss://api.openai.com/v1/realtime?model=gpt-realtime-2.1 mono`. Compatible backends using standard JSON events or raw audio may override either rate with a supported multiple of 8000 from 8000 through 48000.
- For raw PCM custom backends, prefer `uuid_raw_audio_stream ${uuid} start ...`. The older `STREAM_RAW_AUDIO=true` + `uuid_openai_audio_stream ... start ...` flow is deprecated, still supported for backward compatibility, and will be removed in the next major release.

## Installation

### Dependencies

To build the module on Linux with its default TLS support, install the FreeSWITCH development headers and the OpenSSL, Zlib, and SpeexDSP development packages. OpenSSL is optional only when configuring the build with `-DUSE_TLS=OFF`; other platforms use the TLS backend selected by IXWebSocket.

Depending on your Linux distribution, you can install them like this:

#### Debian / Ubuntu

```bash
sudo apt-get install -y libfreeswitch-dev libssl-dev zlib1g-dev libspeexdsp-dev
```

#### RHEL / Fedora / Rocky

```bash
sudo dnf install -y freeswitch-devel openssl-devel zlib-devel speexdsp-devel
```

For other distributions, please refer to your package manager documentation to install the equivalent packages.

### Building

After cloning, initialize the IXWebSocket submodule:

```sh
git submodule update --init --recursive
```

#### Custom path

If FreeSWITCH was installed from source under `/usr/local/freeswitch`, add its pkg-config directory:

```sh
export PKG_CONFIG_PATH=/usr/local/freeswitch/lib/pkgconfig
```

To build the module, from the cloned repository:

```sh
mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
make
sudo make install
```

TLS support is enabled by default. Pass `-DUSE_TLS=OFF` to CMake to build without TLS support; that build supports `ws://` endpoints but not `wss://` endpoints.

Normal module unload is refused while streams are attached; stop them before unloading.

### Tests

From the repository root, run the unit and integration suites with Docker:

```sh
TEST_ARTIFACT_DIR="$PWD/build/test-artifacts" ./tests/run-integration.sh
```

See [tests/README.md](tests/README.md) for prerequisites, the fast suite, coverage, and diagnostics.

### Getting started

#### A simple dialplan example

This dialplan streams audio to OpenAI's Realtime API and plays responses back into the call:

```xml
    <extension name="openai">
      <condition field="destination_number" expression="^.*$"> <!-- match all, change based on your needs -->
        <action application="set" data="STREAM_OPENAI_API_KEY=sk-xxxxxxxxxxxxxxxxxx" />
        <action application="set" data="STREAM_DISABLE_AUDIOFILES=true"/>
        <action application="answer" />
        <action application="set"
          data="api_result=${uuid_openai_audio_stream ${uuid} start wss://api.openai.com/v1/realtime?model=gpt-realtime-2.1 mono}" />
        <action application="playback" data="silence_stream://-1//"/>
        <action application="set" data="api_result=${uuid_openai_audio_stream ${uuid} stop}"/>
        <action application="hangup"/>
      </condition>
    </extension>
```

- Replace `sk-xxxxxxxxxxxxxxxxxx` with your OpenAI API key.
- The dialplan starts streaming with `uuid_openai_audio_stream`. Responses are exposed through `mod_openai_audio_stream::json` and the other module events.
- The `silence_stream://-1//` playback provides the media clock required for audio playback. See issue [#16](https://github.com/VoiSmart/mod_openai_realtime/issues/16).

#### Next steps

For production integrations, an external application can receive FreeSWITCH events and control the call through the Event Socket Library (ESL) or another FreeSWITCH interface.

This supports function calls, instruction updates, and other interactions with OpenAI's Realtime API. See the [OpenAI Realtime documentation](https://platform.openai.com/docs/guides/realtime) and [API reference](https://platform.openai.com/docs/api-reference/realtime) for request and response details.

### Channel variables

The following channel variables configure the default stream when it starts without `config=`. They are read only at
start; later changes do not affect a running stream, even when it reconnects. Other streams use only
`STREAM_SUPPRESS_LOG` and `STREAM_DISABLE_AUDIOFILES`; see [Stream configuration](#stream-configuration).

| Variable                               | Description                                             | Default |
| -------------------------------------- | ------------------------------------------------------- | ------- |
| STREAM_PROTOCOL                        | `realtime`, `realtime-beta` or `live`; see [Protocols](#protocols) | realtime |
| STREAM_MESSAGE_DEFLATE                 | no effect: messages are always sent uncompressed        | off     |
| STREAM_HEART_BEAT                      | number of seconds (1 to 3600), interval to send the heart beat | off     |
| STREAM_SUPPRESS_LOG                    | true or 1, suppresses WebSocket and `send_json` payloads in module logs, not in events | off     |
| STREAM_BUFFER_SIZE                     | buffer duration in milliseconds, divisible by 20, max 1000 | 20      |
| STREAM_EXTRA_HEADERS                   | JSON object for additional headers in string format; merged with the Authorization header when STREAM_OPENAI_API_KEY is set (Authorization takes precedence) | none    |
| STREAM_NO_RECONNECT                    | true or 1, disables automatic WebSocket reconnection; after a close, an active stream drains queued playback before stopping, while a paused stream stops immediately | off     |
| STREAM_TLS_CA_FILE                     | CA cert or bundle, or the special values SYSTEM or NONE | SYSTEM  |
| STREAM_TLS_KEY_FILE                    | optional client key for WSS connections                 | none    |
| STREAM_TLS_CERT_FILE                   | optional client cert for WSS connections                | none    |
| STREAM_TLS_DISABLE_HOSTNAME_VALIDATION | true or 1 disable hostname check in WSS connections     | false   |
| STREAM_DISABLE_AUDIOFILES              | true or 1, disables debug audio files generation in tmp | false   |
| STREAM_OPENAI_API_KEY                  | OpenAI API key used for official OpenAI endpoints       | none    |
| STREAM_RAW_AUDIO                       | true or 1, deprecated legacy raw-mode switch for `uuid_openai_audio_stream` | false   |

- `STREAM_HEART_BEAT` keeps otherwise idle connections active through intermediaries such as load balancers.
- `STREAM_BUFFER_SIZE` is the duration of each caller-audio chunk sent to the backend. It defaults to the 20 ms FreeSWITCH frame duration.
- Authenticate official OpenAI endpoints with `STREAM_OPENAI_API_KEY` or an `Authorization` header in
  `STREAM_EXTRA_HEADERS`. Compatible backends may use their own headers or require no authentication.
- `start` rejects CR/LF characters in the WebSocket URI, extra header names or values, and API key.

- Extra headers should be a JSON object with key-value pairs representing additional HTTP headers. Each key should be a header name, and its corresponding value should be a string.
  ```json
  {
      "Header1": "Value1",
      "Header2": "Value2",
      "Header3": "Value3"
  }
  ```
- WebSocket automatic reconnection is enabled by default. Set `STREAM_NO_RECONNECT=true` to disable it.
- TLS (for WSS) options can be fine-tuned with the `STREAM_TLS_*` channel variables:
  - `STREAM_TLS_CA_FILE` selects a CA certificate or bundle. `SYSTEM` uses the system defaults; `NONE` disables peer verification.
  - `STREAM_TLS_CERT_FILE` selects an optional client TLS certificate.
  - `STREAM_TLS_KEY_FILE` selects the corresponding optional client key.
  - `STREAM_TLS_DISABLE_HOSTNAME_VALIDATION` if `true`, disables the check of the hostname against the peer server certificate.
    It defaults to `false`, which enforces a hostname match.

### Stream configuration

`config=<base64json>` on `start` gives one stream its own connection settings, so streams on the same channel can use
different backends and credentials. The value is the Base64 encoding of a JSON object; every key is optional:

| Key | Type | Replaces | Default |
| --- | --- | --- | --- |
| `protocol` | `realtime`, `realtime-beta` or `live` | `STREAM_PROTOCOL` | `realtime` |
| `api_key` | non-empty string | `STREAM_OPENAI_API_KEY` | none |
| `headers` | object of string values | `STREAM_EXTRA_HEADERS` | none |
| `tls.ca_file` | non-empty string: a path, `SYSTEM` or `NONE` | `STREAM_TLS_CA_FILE` | `SYSTEM` |
| `tls.cert_file` | non-empty string, required with `key_file` | `STREAM_TLS_CERT_FILE` | none |
| `tls.key_file` | non-empty string, required with `cert_file` | `STREAM_TLS_KEY_FILE` | none |
| `tls.disable_hostname_validation` | boolean | `STREAM_TLS_DISABLE_HOSTNAME_VALIDATION` | `false` |
| `heart_beat` | integer seconds, 1 to 3600 | `STREAM_HEART_BEAT` | off |
| `buffer_ms` | multiple of 20, from 20 to 1000 | `STREAM_BUFFER_SIZE` | `20` |
| `no_reconnect` | boolean | `STREAM_NO_RECONNECT` | `false` |
| `suppress_log` | boolean | `STREAM_SUPPRESS_LOG` | `false` |
| `disable_audiofiles` | boolean | `STREAM_DISABLE_AUDIOFILES` | `false` |

For example, encode the config on a single line (GNU `base64` wraps long output without `-w0`) and pass it to `start`:

```bash
CONFIG=$(printf '%s' '{"api_key": "sk-...", "no_reconnect": true}' | base64 -w0)
fs_cli -x "uuid_openai_audio_stream <uuid> start wss://asr.example/realtime mono send stream=asr config=$CONFIG"
```

`api_key` sends `Authorization: Bearer <api_key>`. Use it or an `Authorization` entry in `headers`, not both.
Header names are compared case-insensitively and must be unique. For a stream started with `config=`, only the API
family selects raw audio mode: use `uuid_raw_audio_stream`. The deprecated `STREAM_RAW_AUDIO` is then ignored with a
warning.

Each stream reads its settings from one source. With `config=`, a missing key takes its default, never the channel
variable, so credentials cannot reach another backend. Without it, `default` uses the channel variables and named
streams use the defaults. `STREAM_SUPPRESS_LOG=true` and `STREAM_DISABLE_AUDIOFILES=true` on the channel
still apply to every stream: a config can add these restrictions but not remove them. A named stream started without
`config=` logs a warning naming the connection variables set on the channel that it ignores; `config=e30=` (`{}`)
selects the defaults explicitly without the warning.

The config is validated before the stream starts. Invalid Base64 or JSON, unknown or duplicate keys, wrong types, and
CR or LF in the API key or headers return `-ERR Invalid start config: ...`. The error names a known key but never
includes a value or an unknown key. `config=` must be lowercase and follow the command, without spaces or double
quotes. Module logs never include the config, even when it is mistyped.

Base64 protects the JSON from FreeSWITCH argument splitting; it is not encryption. Start streams that need
credentials from ESL or a script, not from the dialplan: FreeSWITCH writes dialplan action data to its debug log and
to the call flow of XML and JSON CDRs, including a `config=` value. Channel variables appear in channel events and
CDRs too. Commands sent through the API are not in CDRs, but FreeSWITCH copies their arguments, including those of
`uuid_setvar`, into its `API` event (`API-Command-Argument`), and those of `bgapi` also into `BACKGROUND_JOB`
(`Job-Command-Arg`). Give event socket access only to clients allowed to read the credentials.

### Protocols

The protocol tells the module which backend API it is talking to:

| Protocol | Channel audio | Backend audio | End of backend audio |
| --- | --- | --- | --- |
| `realtime` (default) | `input_audio_buffer.append` | `response.output_audio.delta` | `response.output_audio.done` |
| `realtime-beta` | `input_audio_buffer.append` | `response.audio.delta` | `response.audio.done` |
| `live` | `session.input_audio.append` | `session.output_audio.delta` | none |

`realtime` is the current OpenAI Realtime API. `realtime-beta` has the names used before its general availability:
OpenAI no longer serves them, but some compatible backends do. The rest of this document uses the `realtime` event
names; [GPT-Live](#gpt-live) lists what works differently there.

The module does not translate messages: JSON events and `send_json` keep the names and session format of the backend.
It does not add the `OpenAI-Beta` header either; set it with the other headers if a backend requires it. An unknown
protocol makes `start` return `-ERR`.

#### GPT-Live

Select the protocol in the stream config, or with `STREAM_PROTOCOL` for the default stream:

```bash
CONFIG=$(printf '%s' '{"protocol": "live", "api_key": "sk-...", "no_reconnect": true}' | base64 -w0)
fs_cli -x "uuid_openai_audio_stream <uuid> start wss://api.openai.com/v1/live/sessions mono config=$CONFIG"
```

The client opens the session:

1. Wait for `mod_openai_audio_stream::connect`.
2. Send `session.start`. The model goes here, not in the URI:

   ```bash
   START=$(printf '%s' '{"type": "session.start", "session": {"model": "gpt-live-1.2", "audio": {"format": {"type": "audio/pcm", "rate": 24000}}}}' | base64 -w0)
   fs_cli -x "uuid_openai_audio_stream <uuid> send_json $START"
   ```

   The format applies to both directions. For `"rate": 16000`, start the stream with `mono 16k 16k`.
3. Channel audio starts flowing after the backend answers `session.started`. Earlier audio is discarded, including
   any partial packet buffered for `buffer_ms`.

To close it, send `session.close`, wait for the `session.closed` JSON event with the final usage, and `stop` the stream.
On `session.closed` the module stops sending channel audio even if the WebSocket stays open. It forwards the event
to the client. A later WebSocket disconnect also ends a stream with `no_reconnect`.

The example disables reconnection because every connection needs a new session, with its own history and cost. A client
that allows it must send `session.start` after each `connect`, but not when it has seen `session.closed`.

GPT-Live audio is continuous in both directions, silence included, which changes some behavior:

- While `send` is muted the module keeps sending audio, as silence. `pause` sends nothing, and GPT-Live expects
  continuous input: use `mute` while the session is open.
- The backend stops speaking by itself when interrupted, so there is no barge-in event to handle.
- `openai_speech_start` and `openai_speech_stop` are not emitted, because GPT-Live does not mark the end of its speech.
  Its transcript events do not follow playback timing.
- The playback queue keeps at most the latest 2 seconds of audio, even when a single delta is longer. Silent deltas
  only fill the queue up to 200 ms. Audio received during a `pause` is dropped.
- Debug audio files and `play` events are disabled.
- Raw audio mode and `stereo` are rejected, and so are rates other than 16k or 24k or different in the two directions.

### Runtime Limits

The module bounds JSON nesting, application-level peer processing and playback memory:

- After IXWebSocket has assembled an inbound text or binary message, payloads larger than 8 MiB are dropped before JSON, Base64, or PCM processing. This does not bound WebSocket transport aggregation or decompression.
- JSON nested deeper than 128 levels is rejected before parsing: backend messages are dropped, while `send_json` and final `stop` payloads return `-ERR` (stop still completes).
- Realtime and Realtime Beta queue up to 180 seconds of decoded playback audio. Incoming audio that would exceed
  this capacity is dropped. Overflow logging resumes after the backlog falls below half capacity.
  [GPT-Live](#gpt-live) uses the shorter queue described above.
- The number of streams per channel is not limited. Each start allocates buffers that are released only at hangup, so
  prefer `pause` and `mute` to frequent restarts.
- Debug WAV files accumulate until stream cleanup, with no per-stream disk limit. Set `STREAM_DISABLE_AUDIOFILES=true` to disable them.

## Raw Audio Mode

With raw audio mode enabled, the module acts as a bidirectional PCM16 audio bridge over WebSocket. This is intended for compliant custom backends that exchange raw PCM16 over WebSocket and want to avoid the JSON+base64 overhead used by the standard OpenAI path.

Raw audio mode can be enabled in two ways:

- Preferred: start the stream with `uuid_raw_audio_stream`.
- Deprecated legacy path: set `STREAM_RAW_AUDIO=true` and start with `uuid_openai_audio_stream`. This remains supported for backward compatibility, emits a runtime warning, and will be removed in the next major release.

In both cases the module bypasses JSON+base64 encoding and decoding only for audio payloads and uses raw PCM16 binary WebSocket frames instead.

### How It Works

- **Send direction (User -> Server):** caller audio is sent as binary WebSocket frames containing raw PCM16 little-endian samples, instead of JSON `input_audio_buffer.append` messages with base64-encoded audio.
- **Receive direction (Server -> User):** binary WebSocket frames are treated as raw PCM16 audio and fed directly into the playback pipeline, with resampling applied if needed. Text WebSocket frames are still processed normally through the standard JSON message handler.

### Control Events

Because text frames continue to be processed through the normal `processMessage()` path even in raw audio mode, the backend can and should still send JSON text frames for control events.

| Feature | Required text event from backend | Effect |
| --- | --- | --- |
| Barge-in (user interrupts playback) | `{"type":"input_audio_buffer.speech_started"}` | Clears audio queue and playback buffer; fires `openai_speech_stop` if playback was active |
| User speech stopped | `{"type":"input_audio_buffer.speech_stopped"}` | Logged; playback remains cleared until new audio arrives |
| Audio response complete | `{"type":"response.output_audio.done"}` | Sets response done flag and allows `openai_speech_stop` to fire after playback drains |
| Error reporting | Any JSON with `"type"` containing `"error"` | Logged as error |

Without these text events, the related features will not work correctly. In particular, without `response.output_audio.done`, the `mod_openai_audio_stream::openai_speech_stop` event will not fire after playback completes.

All JSON text events, including the control events above, continue to be forwarded as
`mod_openai_audio_stream::json` events unless they contain a valid audio delta consumed for playback. A `send` stream
discards incoming audio deltas and binary audio without decoding, playback, debug files, or forwarding audio payloads to ESL.

### Dialplan Example

```xml
<action application="answer" />
<action application="set" data="STREAM_DISABLE_AUDIOFILES=true"/>
<action application="set" data="api_result=${uuid_raw_audio_stream ${uuid} start ws://backend:8080 mono 24k 16k}" />
<action application="playback" data="silence_stream://-1//"/>
```

If you still need the deprecated legacy path for compatibility, this remains valid for now:

```xml
<action application="set" data="STREAM_RAW_AUDIO=true"/>
<action application="set" data="api_result=${uuid_openai_audio_stream ${uuid} start ws://backend:8080 mono 24k 16k}" />
```

### Backend Requirements

A compliant custom backend using raw audio mode must:

1. Accept little-endian PCM16 capture frames at the configured `send-rate`. The capture is mono for `mono` and
   `mixed`, or two-channel interleaved PCM16 for `stereo`.
2. Send little-endian mono PCM16 playback frames at the configured `playback-rate`.
3. Send control events as JSON text WebSocket frames.

## API

### Multiple streams on one channel

Use `stream=<name>` to select a stream on the channel. Names contain 1–64 lowercase ASCII letters, digits,
underscores or hyphens. Without a selector, commands address the stream named `default`, except `list`, which returns
all streams. Names are shared by both API families and can be reused after the stream stops.

The optional start argument `send`, `recv` or `both` selects the audio direction, from FreeSWITCH's perspective:

| Direction | Channel audio → backend | Backend audio → channel |
| --- | --- | --- |
| `send` | Yes | Discarded |
| `recv` | Disabled | Yes |
| `both` (default) | Yes | Yes |

Every direction still exchanges JSON control messages and accepts `send_json`, which forwards any valid JSON,
including audio messages. `send` and `both` require a mix type (`mono`, `mixed` or `stereo`); `recv` rejects it and
takes only an optional playback rate.

A channel can have multiple `send` streams and **one playback-capable stream** (`recv` or `both`). Starting another
playback-capable stream returns `-ERR`, including while the existing receiver is paused or muted. Stop it to release
the playback slot. The module replaces channel playback frames; it does not mix multiple backend voices.

For example, one voice bot plus independent transcription and analysis backends on the same leg, each with its own
[configuration](#stream-configuration):

```text
uuid_openai_audio_stream <uuid> start wss://bot.example/realtime mono stream=bot config=<bot-config>
uuid_openai_audio_stream <uuid> start wss://transcription.example/realtime mono send stream=transcription config=<asr-config>
uuid_openai_audio_stream <uuid> start wss://analysis.example/realtime mixed send stream=analysis config=<analysis-config>
uuid_openai_audio_stream <uuid> pause stream=analysis
uuid_openai_audio_stream <uuid> stop stream=transcription
```

For separate capture and playback services:

```text
uuid_openai_audio_stream <uuid> start wss://capture.example/realtime stereo 16k send stream=capture
uuid_openai_audio_stream <uuid> start wss://speech.example/realtime recv 24k stream=speaker
```

Barge-in is per stream: to interrupt playback here, the speech backend must send
`input_audio_buffer.speech_started` on its own connection. The same event from the capture backend has no effect on
`speaker`.

Reconnection and terminal close are per stream too; hangup closes all of them. Muting or unmuting a direction disabled
at start returns `-ERR`, while `mute all` and `unmute all` affect only the enabled ones.

### Commands

The FreeSWITCH module exposes the following API commands:

```text
uuid_openai_audio_stream <uuid> start <ws-uri> <mix-type> [<send-rate>] [<playback-rate>] [mute_user] [both] [stream=<name>] [config=<base64json>]
uuid_openai_audio_stream <uuid> start <ws-uri> <mix-type> [<send-rate>] [mute_user] send [stream=<name>] [config=<base64json>]
uuid_openai_audio_stream <uuid> start <ws-uri> recv [<playback-rate>] [stream=<name>] [config=<base64json>]
```
The forms start a bidirectional, a capture-only and a playback-only stream. `config=` is described in
[Stream configuration](#stream-configuration).

Attaches a media bug and starts streaming PCM16 audio to the WebSocket server. The default send rate is 24 kHz, matching the OpenAI Realtime API requirement. If `send-rate` differs from the channel codec rate, audio is resampled. Passing `mute_user` delays caller audio until an explicit `unmute`.

- `uuid` - FreeSWITCH channel unique ID
- `ws-uri` - WebSocket URL using either `ws://` or `wss://`. A query without a path is preserved by adding `/`:
  `ws://host?x=1` becomes `ws://host/?x=1`.
- `mix-type` - choice of
  - "mono" - single channel containing caller's audio
  - "mixed" - single channel containing both caller and callee audio
  - "stereo" - two channels with caller audio in one and callee audio in the other.
- `send-rate` - optional, the sample rate to which caller audio is resampled before sending to the server, choice of
  - "8k" = 8000 Hz
  - "16k" = 16000 Hz
  - "24k" = 24000 Hz (default)
  - or a decimal multiple of 8000 up to 48000 (`32000`, `40000`, or `48000`)
- `playback-rate` - optional, the sample rate at which audio arrives from the server. The module resamples from this rate to the channel codec rate for playback. Choice of
  - "8k" = 8000 Hz
  - "16k" = 16000 Hz
  - "24k" = 24000 Hz (default)
  - or a decimal multiple of 8000 up to 48000 (`32000`, `40000`, or `48000`)
  - If omitted, defaults to 24000 (OpenAI Realtime API rate). For a compatible backend using standard JSON events or raw audio at another rate, set this to match the source audio.
- `mute_user` - optional flag. When present, the module initialises muted and ignores caller audio until an explicit `unmute`.
- Official OpenAI Realtime PCM uses `audio/pcm` at a fixed 24 kHz rate, so the module defaults both rates to `24k`; mono is recommended. Compatible backends using standard JSON events or raw audio can override either rate. Set `playback-rate` to the rate sent by the backend to avoid pitch or speed distortion from incorrect resampling.
- See [Raw Audio Mode](#raw-audio-mode) for the backend contract, including required JSON control events such as `response.output_audio.done`.

Playback runs before every other media bug on the channel, whatever the start order. Recorders therefore capture the
backend's audio, while audio modifiers such as `uuid_displace` mix with it or replace it.

```text
uuid_raw_audio_stream <uuid> start <ws-uri> <mix-type> [<send-rate>] [<playback-rate>] [mute_user] [both] [stream=<name>] [config=<base64json>]
```
Uses the same arguments as `uuid_openai_audio_stream ... start ...`, but forces raw PCM16 WebSocket audio framing without requiring the deprecated `STREAM_RAW_AUDIO=true` channel variable. This is the preferred entry point for compliant custom raw-audio backends.

All lifecycle commands (`stop`, `pause`, `resume`, `mute`, `unmute`, `send_json`, and `list`) are available on both `uuid_openai_audio_stream` and `uuid_raw_audio_stream`, because `uuid_raw_audio_stream` only changes how `start` selects raw audio mode and does not create a separate control plane. For clarity and consistency, prefer controlling the stream through the same API family used for `start`.

```text
uuid_openai_audio_stream <uuid> send_json <base64json> [stream=<name>]
```
Sends one complete, NUL-free UTF-8 JSON value accepted by cJSON to the WebSocket endpoint, without additional
strict JSON syntax checks. The command requires structurally valid Base64, which protects spaces, newlines, and
other characters from FreeSWITCH API parsing. The decoded bytes are forwarded unchanged rather than reserialized.

```text
uuid_openai_audio_stream <uuid> stop [<base64json>] [stream=<name>]
```
Stops the stream. The optional payload follows the same validation rules as `send_json` and is sent before the
WebSocket closes. An invalid final payload is not sent and makes the command return `-ERR`, but teardown still
completes. Unknown options such as `stream-name=bot` and active stream names in place of the payload are rejected
without stopping anything. Select a stream with `stream=<name>`. Backend replies to the final payload are not
delivered. If you need them, use `send_json`, wait for the reply, and then `stop`.

```text
uuid_openai_audio_stream <uuid> pause [stream=<name>]
```
Pauses audio streaming in both directions. Caller audio stops flowing to OpenAI and any OpenAI playback currently buffering into the channel is halted until `resume`.

```text
uuid_openai_audio_stream <uuid> resume [stream=<name>]
```
Resumes audio streaming in both directions after a `pause`.

```text
uuid_openai_audio_stream <uuid> mute [send | recv | all] [stream=<name>]
```
Keeps the media bug alive while silencing the selected audio direction. Defaults to `send` (`user`) when omitted, so a
`recv` stream needs an explicit `recv` or `all`.

- `send` (alias `user`): block channel audio being sent to the backend.
- `recv` (alias `openai`): block OpenAI playback from reaching the channel.
- `all` (alias `both`): mute every audio direction enabled for this stream; an error does not undo changes already applied.

When caller audio becomes muted, the module flushes buffered samples. For `realtime` and `realtime-beta`, it then
sends one second of silence if the WebSocket is connected. For [GPT-Live](#gpt-live), it sends silence continuously
while the session is open.

```text
uuid_openai_audio_stream <uuid> unmute [send | recv | all] [stream=<name>]
```
Re-enables a muted direction, with the same targets and default as `mute`.

```text
uuid_openai_audio_stream <uuid> list [stream=<name>]
uuid_raw_audio_stream <uuid> list [stream=<name>]
```

Lists the module's active streams on this channel, regardless of which API started them. With `stream=<name>`,
returns only that stream, or `-ERR Stream not found` if it is absent. Without a selector, an empty channel returns
`+OK []`. Other modules' media bugs are excluded.

The response is `+OK` followed by a JSON array, for example:

```text
+OK [{"name":"bot","direction":"both","connected":true,"paused":false,"send_muted":false,"recv_muted":false}]
```

`connected` reports whether the WebSocket is open. `paused`, `send_muted` and `recv_muted` report the stream's
control state; a disabled direction always has its mute field set to `false`. Pause and mute do not change
`direction` or release playback ownership. These values are a snapshot and may change immediately after the
command. Array order is unspecified, and new fields may be added: ignore unknown ones. Connection URIs, headers,
credentials and payloads are not included.

### Command responses

Successful commands return `+OK Success`; `list` returns `+OK` followed by its JSON array. Failures return one `-ERR`
line with a reason and, once validated, the selected stream name:

```text
-ERR Stream not found [stream=transcription]
-ERR Playback is already enabled by stream 'bot' [stream=speaker]
-ERR Invalid send sample rate; expected a multiple of 8000 from 8000 to 48000 [stream=default]
```

Check the `+OK` or `-ERR` prefix in clients; diagnostic wording is intended for humans. Error replies do not echo
connection URIs, credentials or JSON payloads. Calling either API without arguments still displays its usage.

For `start`, `+OK` confirms local startup; wait for `connect` before treating the WebSocket as connected. Connection
failures are asynchronous `error` events. Some control failures occur after a state change: a rejected final stop
payload returns `Stream stopped; final message failed: ...`, while failure to send mute silence reports
`User audio muted; ...`. In both cases the indicated stop or mute has already taken effect.

## Events

Every module event includes `Unique-ID` (channel UUID) and `Stream-Name` (including `default`).
Filter by both when handling multiple streams on the same channel.
Named streams include their name in debug WAV filenames; each stream removes its own files on teardown.

The module generates the following event types:

- `mod_openai_audio_stream::json`
- `mod_openai_audio_stream::connect`
- `mod_openai_audio_stream::disconnect`
- `mod_openai_audio_stream::error`
- `mod_openai_audio_stream::play`
- `mod_openai_audio_stream::openai_speech_start`
- `mod_openai_audio_stream::openai_speech_stop`

In raw audio mode, control messages from the backend, such as `input_audio_buffer.speech_started` and `input_audio_buffer.speech_stopped`, are still received as JSON text frames and handled through the normal message-processing path. They are not emitted as dedicated FreeSWITCH events by the module. Instead:

- `input_audio_buffer.speech_started` is used internally for barge-in, clearing queued playback audio, and is also
  forwarded through the normal JSON event flow. This typically corresponds to VAD being triggered by the backend.
- `input_audio_buffer.speech_stopped` is logged and forwarded through the normal JSON event flow.
- `mod_openai_audio_stream::openai_speech_start` is emitted when playback starts, with body `{"status":"started"}`.
- `mod_openai_audio_stream::openai_speech_stop` is emitted when playback drains after `response.output_audio.done`, or is interrupted by barge-in, with body `{"status":"stopped"}`.

### json

Forwards a text message received from the WebSocket endpoint.

#### FreeSWITCH event generated

**Name**: mod_openai_audio_stream::json
**Body**: WebSocket server response

### connect

Successfully connected to the WebSocket server.

#### FreeSWITCH event generated

**Name**: mod_openai_audio_stream::connect
**Body**: JSON
```json
{
	"status": "connected"
}
```

### disconnect

Disconnected from the WebSocket server.

#### FreeSWITCH event generated

**Name**: mod_openai_audio_stream::disconnect
**Body**: JSON
```json
{
	"status": "disconnected",
	"message": {
		"code": 1000,
		"reason": "Normal closure"
	}
}
```

- code: `<int>`
- reason: `<string>`

### error

A WebSocket connection attempt failed. The event contains the transport diagnostics.

#### FreeSWITCH event generated

**Name**: mod_openai_audio_stream::error
**Body**: JSON
```json
{
	"status": "error",
	"message": {
		"retries": 1,
		"error": "Expecting status 101 (Switching Protocol), got 403 status connecting to wss://localhost, HTTP Status line: HTTP/1.1 403 Forbidden\r\n",
		"wait_time": 100,
		"http_status": 403
	}
}
```
- retries: `<int>`, error: `<string>`, wait_time: `<number, milliseconds>`, http_status: `<int>`

Connection failures log these diagnostics by default. With `STREAM_SUPPRESS_LOG=true`, details remain available in
the event body but are omitted from the module log because an error reason can contain the connection URI.

### play

OpenAI typically returns JSON objects containing Base64-encoded audio to be played to the user. When raw audio mode is enabled with a compatible custom backend, playback audio can also arrive as binary PCM frames.
Audio delta events may include additional fields; playback requires only `type` and `delta`.
The `delta` must be structurally valid standard or URL-safe Base64; padding is optional. Malformed audio is rejected
instead of being decoded partially.
In raw audio mode, binary PCM frames only carry audio data. Control and lifecycle expectations are described in the [Raw Audio Mode](#raw-audio-mode) section.
```json
{
  ...
  "type": "response.output_audio.delta",
  "delta": "BASE64_ENCODED_AUDIO...",
  ...
}
```

By default, the module writes received PCM16 playback chunks as temporary WAV files using the configured playback
sample rate. For a JSON audio delta, `mod_openai_audio_stream::play` preserves the other fields, removes the Base64
`delta`, and adds `file`. A raw binary chunk produces an event containing only `file`. PCM16 samples split across
consecutive JSON deltas or raw binary frames are joined before a debug file is emitted, so an input message does not
necessarily map one-to-one to a WAV.
The `play` event reports file creation, not whether the audio reached the caller.

```json
{
  "type": "response.output_audio.delta",
  "file": "/path/to/the/file"
}
```

Set `STREAM_DISABLE_AUDIOFILES=true` to disable both file generation and `play` events. The module also removes the Base64 audio from its debug log. Temporary files are removed when the stream is cleaned up.
