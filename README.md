# Lib-Speech

Lib-Speech is a C++20 native speech recognition (STT) and text-to-speech (TTS) library for
[HuxerUI](https://github.com/HuxerUI/HuxerUI). `SpeechRecognizer` provides streaming interim and final speech
recognition, locale discovery, and on-device offline capability queries. `SpeechSynthesizer` provides voice discovery,
normalized rate/pitch/volume control, queueing and interruption, pause/resume where supported, and UTF-8 word-progress
callbacks. Both services can be used independently.

Include `<huxerui/speech.h>` and link `HuxerUI::Speech`, or `import Speech;` in an mcpp C++ module project. All public
types live in the `huxerui::speech` namespace. [Public API](include/huxerui/speech.h)

## Integration

The library targets HuxerUI 0.7.0. CMake consumers require CMake 3.20 or later and a C++20 toolchain. mcpp consumers
use C++23.

### CMake

Load the SDK with `find_package(HuxerUI CONFIG REQUIRED)` and create your application target with `huxerui_add_app()`.
Then add **one** of the following `huxerui_use_library()` declarations. Replace `my_app` with your application target.

#### Pin a Git tag

Set `LIB_SPEECH_TAG` to a release tag in the [Lib-Speech repository](https://github.com/HuxerUI/Lib-Speech/tags). Pass
the plain tag name without the `refs/tags/` prefix.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Speech
    URL "https://github.com/HuxerUI/Lib-Speech.git"
    TAG "${LIB_SPEECH_TAG}"
)
```

#### Pin a Git commit

Set `LIB_SPEECH_COMMIT` to a full 40-character Git commit SHA for reproducible builds on untagged revisions.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Speech
    URL "https://github.com/HuxerUI/Lib-Speech.git"
    COMMIT "${LIB_SPEECH_COMMIT}"
)
```

Linkage is private by default. Pass `PUBLIC` if another library exposes `huxerui::speech` types in its public headers.

### mcpp

Add `Lib-Speech` to the `[dependencies]` table in `mcpp.toml` and import the `Speech` module:

```toml
[dependencies]
Lib-Speech = { git = "https://github.com/HuxerUI/Lib-Speech.git", tag = "v0.1.0" }
```

```cpp
import huxerui;
import Speech;
```

## Quick start

Register `huxerui::speech::Install` once in `AppOptions::application_hooks`. Installation makes `SpeechRecognizer` and
`SpeechSynthesizer` available through `UseService<T>()`. Platform engines and audio resources are acquired lazily on
first use.

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/speech.h>

using namespace huxerui;
using namespace huxerui::speech;

[[huxerui::composable]]
View App() {
  const auto tasks = UseTaskScope();
  const auto synthesizer = UseService<SpeechSynthesizer>();
  const auto status = UseState(std::string("Idle"));

  return Column{
      Button("Speak").OnClick([tasks, synthesizer, status] {
        tasks.Launch([synthesizer, status]() -> Task<void> {
          auto result = co_await synthesizer->SpeakAsync(
              {
                  .text = "Hello from HuxerUI Speech.",
                  .rate = 1.0F,
                  .pitch = 1.0F,
                  .volume = 1.0F,
                  .queue_mode = QueueMode::Interrupt,
              },
              {
                  .on_start = [status](UtteranceId) { status = "Speaking"; },
                  .on_finish = [status](const UtteranceOutcome& outcome) {
                    status = outcome.reason == UtteranceEndReason::Completed ? "Completed" : "Stopped";
                  },
              });
          if (!result.Succeeded()) {
            status = result.Error().message;
          }
        });
      }),
      Text(status),
  };
}

const Application application{
    App,
    {.application_hooks = {huxerui::speech::Install}},
};
```

### Streaming speech recognition

Query capabilities and obtain platform authorization before calling `StartAsync()`. Keep the returned
`RecognitionSession` alive while listening, call `FinishAsync()` to flush the final segment gracefully, or call
`CancelAsync()` to abort immediately.

```cpp
Task<void> DictateOnce(State<std::string> interim, State<std::string> committed) {
  auto recognizer = UseService<SpeechRecognizer>();
  const auto access = co_await recognizer->RequestAccessAsync();
  if (!access.Succeeded() || !access.Value().Ready()) co_return;

  auto started = co_await recognizer->StartAsync(
      {
          .locale = "en-US",
          .interim_results = true,
          .continuous = false,
          .offline = OfflinePolicy::Auto,
          .monitor_audio_level = true,
      },
      {
          .on_result = [interim, committed](const RecognitionResult& r) {
            if (r.is_final) {
              committed = r.text;
              interim = std::string{};
            } else {
              interim = r.text;
            }
          },
      });
  if (!started.Succeeded()) co_return;

  auto session = std::move(started).Value();
  co_await Delay(5s);
  const auto finished = co_await session.FinishAsync();
  if (!finished.Succeeded()) {
    co_await session.CancelAsync();
  }
}
```

### Integrating with Lib-AgentKit

Lib-Speech does not depend on `Lib-AgentKit`, and its primitives map directly onto `Lib-AgentKit`'s UI and event hooks:

- **Voice input to composer**: Write streaming interim `RecognitionResult::text` updates into
  `AgentChatComposerOptions::draft` and submit finalized transcripts through `Conversation::SendAsync()`.
- **Streaming assistant playback**: Observe incremental `MessageDelta` events from `Conversation::ObserveEventsAsync()`,
  split incoming text on sentence boundaries, and feed sentences into `SpeechSynthesizer::EnqueueAsync()` with
  `QueueMode::Append`.
- **Completed reply playback**: Attach a playback action via `AgentChatReplyActions` and highlight active words using
  `SpeechProgress::utf8_offset` and `SpeechProgress::utf8_length`, which share `Lib-AgentKit`'s UTF-8 byte indexing.
- **Barge-in**: Call `synthesizer->StopAsync()` before starting a new `SpeechRecognizer::StartAsync()` turn so user
  speech immediately interrupts assistant playback.

## API behavior

All methods, lazy `Task` continuations, and callbacks execute on the owning HuxerUI application thread. Call and await
operations from UI event handlers, `TaskScope` tasks, or committed `Lifecycle` setup outside composition.

### Recognition lifecycle and offline policy

- Only one `RecognitionSession` may run per application runtime at a time; overlapping `StartAsync()` calls fail with
  `SpeechErrorCode::Busy`.
- Interim hypotheses for the same utterance share a `segment_id` and replace earlier interim text until `is_final` is
  `true`.
- Application backgrounding interrupts an active recognition session with `RecognitionEndReason::Interrupted`.
- Destroying a live `RecognitionSession` initiates non-blocking cancellation and suppresses further callbacks.
- `OfflinePolicy::RequireOnDevice` enforces strictly local recognition and fails with `SpeechErrorCode::NetworkRequired`
  or `SpeechErrorCode::Unavailable` when the selected locale or platform cannot run offline.

### Synthesis parameters, queueing, and progress

| Parameter | Default | Valid range | Behavior |
| --- | --- | --- | --- |
| `rate` | `1.0F` | `[0.25, 4.0]` | Normalized linear speed multiplier mapped to each platform's native rate curve |
| `pitch` | `1.0F` | `[0.5, 2.0]` | Normalized pitch multiplier mapped to each platform's native pitch scale |
| `volume` | `1.0F` | `[0.0, 1.0]` | Output gain (`0.0` silent, `1.0` unity gain) |

- `QueueMode::Append` enqueues utterances in FIFO order; `QueueMode::Interrupt` stops active speech, delivers
  `UtteranceEndReason::Interrupted` to interrupted active and queued items, and starts the new utterance.
- `CancelAsync(id)` removes a specific queued utterance or interrupts the matching active utterance and advances the
  queue.
- `SpeechProgress::utf8_offset` and `SpeechProgress::utf8_length` convert native UTF-16 code-unit indices (Apple
  `NSRange`, Windows `SpeechCue`, Android `onRangeStart`, Web `charIndex`) into exact UTF-8 byte boundaries in
  `UtteranceRequest::text`.

### Error categories

| `SpeechErrorCode` | Meaning |
| --- | --- |
| `Unsupported` | The platform, OS version, or engine does not implement this operation (for example Android TTS pause or Linux native STT). |
| `Unavailable` | No usable speech engine, locale, or voice is currently installed or ready. |
| `PermissionRequired` | Microphone or speech recognition authorization has not been requested yet. |
| `PermissionDenied` | Authorization was denied, or an OS privacy switch (such as Windows Online Speech Recognition) blocks access. |
| `ConfigurationMissing` | A required app declaration is missing (such as Apple `Info.plist` usage descriptions). |
| `Busy` | Another recognition session is active or the audio route is occupied. |
| `InvalidArgument` | An empty text, malformed BCP-47 tag, out-of-range parameter, or unknown `UtteranceId` was supplied. |
| `NetworkRequired` | Offline operation was requested for a locale or voice that requires network access. |
| `NetworkFailed` | Network-backed recognition or synthesis failed due to connectivity issues. |
| `NoSpeech` / `NoMatch` | Recognition timed out without speech or could not match spoken audio. |
| `Interrupted` | System audio interruption, backgrounding, or an explicit stop ended the operation. |
| `Closed` | The application speech service retired or a session handle was moved from. |
| `Failed` | An underlying platform operation failed without a more specific portable category. |

## Platform support

| Platform | STT backend | TTS backend | Platform requirements & notes |
| --- | --- | --- | --- |
| **iOS (15+)** | `Speech.framework` + `AVAudioEngine` + `AVAudioSession` | `AVSpeechSynthesizer` | Independent iOS implementation. Host `Info.plist` must declare `NSMicrophoneUsageDescription` and `NSSpeechRecognitionUsageDescription` when using STT. Manages `AVAudioSession` categories and interruption notifications. Auto-punctuation and Premium voice quality require iOS 16+. |
| **macOS (12+)** | `Speech.framework` + `AVAudioEngine` | `AVSpeechSynthesizer` | Independent macOS implementation. Host `Info.plist` must declare `NSMicrophoneUsageDescription` and `NSSpeechRecognitionUsageDescription` when using STT, with Audio Input enabled for sandboxed apps. Auto-punctuation and Premium voice quality require macOS 13+. |
| **Windows (10/11)** | WinRT `Windows.Media.SpeechRecognition.SpeechRecognizer` | WinRT `Windows.Media.SpeechSynthesis.SpeechSynthesizer` + `MediaPlayer` | Runs WinRT work on an isolated MTA worker thread. Online dictation requires enabling *Online speech recognition* in Windows Privacy Settings; offline recognition requires an installed Windows speech language pack. Emits word-boundary progress via `SpeechCue` timed metadata tracks. |
| **Android (API 23+)** | `android.speech.SpeechRecognizer` | `android.speech.tts.TextToSpeech` | Library manifest declares `<queries>` for `RecognitionService` and `TTS_SERVICE` (required on Android 11+). Host apps using STT must declare `android.permission.RECORD_AUDIO` and obtain `Permission::Microphone` via `ApplicationHandle::RequestPermissionAsync()`. API 33+ enables exact on-device locale queries and biasing strings; API 26+ enables word progress. `PauseAsync()` / `ResumeAsync()` report `Unsupported`. |
| **Web (Emscripten)** | `SpeechRecognition` / `webkitSpeechRecognition` | `window.speechSynthesis` | Requires HTTPS (or `localhost`) and a user gesture. Browsers without `SpeechRecognition` (such as Firefox) report `available = false` / `Unsupported`. Browser TTS handles asynchronous `voiceschanged` loading automatically. |
| **Linux** | `Unsupported` (`available = false`) | Runtime `dlopen` of `libspeechd.so.2` (`speech-dispatcher`) | Zero compile-time dependency on `libspeechd-dev`. When `speech-dispatcher` is installed and running, TTS supports speaking, rate/pitch/volume, voice listing, pause/resume, and stop; otherwise TTS degrades cleanly to `available = false` / `Unavailable`. |

## Preview and tests

Run the interactive preview from `examples/preview` for your target platform:

```sh
cd examples/preview
huxerui run windows --config debug
```

Build and run the contract and platform smoke test suite from the repository root:

```sh
cmake -S . -B build/tests -G Ninja \
    -DHUXERUI_HOME=/path/to/huxerui-sdk \
    -DHUXERUI_SPEECH_BUILD_TESTS=ON \
    -DCMAKE_BUILD_TYPE=Debug
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

## License

Lib-Speech is licensed under the [MIT License](LICENSE).
