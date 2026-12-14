#pragma once

/// @file
/// @brief Cross-platform native speech recognition (STT) and text-to-speech (TTS) for HuxerUI.
///
/// Include <huxerui/speech.h> and link HuxerUI::Speech, or import Speech when using mcpp. Register Install() once in
/// AppOptions::application_hooks, then obtain SpeechRecognizer or SpeechSynthesizer independently through
/// UseService().
///
/// All public methods, lazy Tasks, and callbacks belong to the owning application thread. Start and await operations
/// from UI event handlers, Tasks, or committed Lifecycle setup outside composition. Platform backends acquire native
/// speech engines and audio resources on demand and release them when sessions end or the application retires.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <huxerui/app.h>
#include <huxerui/data.h>
#include <huxerui/task.h>

namespace huxerui::speech {

namespace detail {
class SpeechService;
class RecognitionSessionState;
} // namespace detail

/// @brief Portable categories for speech recognition and synthesis failures.
///
/// Use this category for programmatic error handling and recovery. Inspect SpeechError::message and
/// SpeechError::platform_code for diagnostic logging only.
enum class SpeechErrorCode {
  /// The current platform, operating system version, or speech engine does not implement the requested operation.
  Unsupported,
  /// No usable native speech engine is installed, ready, or provides the requested locale or voice resources.
  Unavailable,
  /// Microphone or native speech recognition authorization has not been requested yet.
  PermissionRequired,
  /// The user denied permission, or a system privacy setting blocks speech recognition.
  PermissionDenied,
  /// A required application package declaration or usage description is missing (for example Info.plist keys on Apple).
  ConfigurationMissing,
  /// Another recognition session is already active, or the audio capture route is currently occupied.
  Busy,
  /// A request option, BCP-47 locale tag, rate, pitch, volume, utterance identifier, or text input is invalid.
  InvalidArgument,
  /// Offline recognition or synthesis was required, but the selected locale or voice requires network access.
  NetworkRequired,
  /// Network-assisted recognition or a network-backed voice failed due to connectivity issues.
  NetworkFailed,
  /// Recognition timed out before detecting usable speech input.
  NoSpeech,
  /// Speech audio was captured, but the recognizer could not produce a matching transcript.
  NoMatch,
  /// Recognition or synthesis was interrupted by the system, application backgrounding, or an explicit stop request.
  Interrupted,
  /// The application speech service has shut down, or the handle has been moved from.
  Closed,
  /// A platform operation failed without a more specific portable category.
  Failed,
};

/// @brief An operational speech failure with a portable category and optional platform diagnostics.
struct SpeechError {
  /// Stable category suitable for application branching and retry decisions.
  SpeechErrorCode code = SpeechErrorCode::Failed;
  /// Human-readable diagnostic text. Wording may vary across platforms and operating system versions.
  std::string message;
  /// Backend-specific error code as text (such as an HRESULT, NSError domain/code, or Android ERROR_* code),
  /// or an empty string when the backend supplies none.
  std::string platform_code;

  bool operator==(const SpeechError&) const = default;
};

/// @brief An owned result from a speech operation that yields a value or a SpeechError.
///
/// Check Succeeded() before calling Value() or Error(). Accessing the inactive branch throws std::logic_error.
/// Move the result with std::move(result).Value() when taking ownership of a move-only value such as
/// RecognitionSession.
/// @tparam T Success payload type, or void when success carries no value.
template <class T> using SpeechResult = Result<T, SpeechError>;

/// @brief Authorization state for microphone capture or native speech recognition access.
enum class SpeechAccess {
  /// The current platform does not require runtime authorization for this capability.
  NotRequired,
  /// The user has not yet been prompted for an authorization decision.
  NotDetermined,
  /// The application currently holds authorization.
  Granted,
  /// Authorization was denied; prompting again may still be possible on some platforms.
  Denied,
  /// Authorization was denied and cannot be prompted again; the user must change it in system settings.
  PermanentlyDenied,
  /// System policy such as parental controls or device management restricts access.
  Restricted,
  /// The platform cannot determine authorization without starting a capture or recognition operation.
  Unknown,
};

/// @brief Combined authorization snapshot for speech recognition.
///
/// Platforms such as iOS and macOS enforce separate microphone and speech recognition grants. Check Ready() before
/// starting recognition, or inspect individual fields to guide the user to the missing grant.
struct RecognitionAccess {
  /// Microphone capture authorization state.
  SpeechAccess microphone = SpeechAccess::Unknown;
  /// Native speech recognition authorization state (NotRequired on platforms without a separate speech grant).
  SpeechAccess speech_recognition = SpeechAccess::Unknown;

  /// @brief Reports whether both microphone and speech recognition access are satisfied.
  /// @return True if both fields are either Granted or NotRequired; false otherwise.
  bool Ready() const noexcept {
    const auto allowed = [](SpeechAccess state) {
      return state == SpeechAccess::Granted || state == SpeechAccess::NotRequired;
    };
    return allowed(microphone) && allowed(speech_recognition);
  }

  bool operator==(const RecognitionAccess&) const = default;
};

/// @brief Controls whether speech recognition may use network services or must run strictly on-device.
enum class OfflinePolicy {
  /// Use platform default routing, preferring on-device models when the operating system selects them.
  Auto,
  /// Require strictly on-device offline recognition; fail with NetworkRequired or Unavailable if unsupported.
  RequireOnDevice,
  /// Permit network-assisted recognition when required by the platform or selected locale.
  AllowNetwork,
};

/// @brief Speech recognition locale metadata reported by the platform backend.
struct LocaleInfo {
  /// BCP-47 locale tag, such as "zh-CN" or "en-US". Pass this value to RecognitionOptions::locale.
  std::string id;
  /// Localized display name supplied by the platform, or empty when unavailable.
  std::string display_name;
  /// True when on-device offline recognition is currently available for this locale.
  bool supports_on_device = false;

  bool operator==(const LocaleInfo&) const = default;
};

/// @brief Snapshot of speech recognition capabilities on the current device and operating system.
///
/// Obtain this snapshot through SpeechRecognizer::QueryCapabilitiesAsync() before exposing dictation controls or
/// offline toggles in the user interface.
struct RecognitionCapabilities {
  /// True when a usable native speech recognition engine is present on this platform and device.
  bool available = false;
  /// True when the backend can deliver incremental interim results prior to finalization.
  bool supports_streaming_interim = false;
  /// True when at least one locale supports strictly on-device offline recognition.
  bool supports_on_device = false;
  /// True when the backend natively supports multi-segment continuous dictation sessions.
  bool supports_continuous = false;
  /// True when RecognitionCallbacks::on_audio_level emits microphone input levels.
  bool supports_audio_level = false;
  /// True when RecognitionOptions::auto_punctuation is honored by the platform engine.
  bool supports_auto_punctuation = false;
  /// True when RecognitionOptions::contextual_phrases biasing is honored by the platform engine.
  bool supports_contextual_phrases = false;
  /// System default recognition locale as a BCP-47 tag, or empty when unspecified.
  std::string default_locale;
  /// Enumerated recognition locales. May be empty on platforms that do not expose a locale catalog (such as Web).
  std::vector<LocaleInfo> locales;

  bool operator==(const RecognitionCapabilities&) const = default;
};

/// @brief Configuration for starting one streaming speech recognition session.
///
/// @code{.cpp}
/// using namespace huxerui::speech;
/// using namespace std::chrono_literals;
///
/// RecognitionOptions options{
///     .locale = "zh-CN",
///     .interim_results = true,
///     .continuous = true,
///     .offline = OfflinePolicy::Auto,
///     .monitor_audio_level = true,
///     .contextual_phrases = {"HuxerUI", "AgentKit"},
///     .silence_timeout = 2s,
/// };
/// @endcode
struct RecognitionOptions {
  /// Target BCP-47 locale tag. Leave empty to use the system default recognition locale.
  std::optional<std::string> locale;
  /// When true, deliver incremental interim hypotheses before each segment is finalized.
  bool interim_results = true;
  /// When false, stop after a single utterance; when true, keep listening across multiple segments where supported.
  bool continuous = false;
  /// Controls on-device offline vs network-assisted recognition routing.
  OfflinePolicy offline = OfflinePolicy::Auto;
  /// Requests automatic punctuation where supported by the operating system.
  bool auto_punctuation = true;
  /// When true and supported, emit normalized [0.0, 1.0] microphone level updates at roughly 50 ms intervals.
  bool monitor_audio_level = false;
  /// Maximum number of transcript candidates to request. Must be at least 1.
  std::uint32_t max_alternatives = 1;
  /// Optional domain terms or command phrases used to bias recognition accuracy where supported.
  std::vector<std::string> contextual_phrases;
  /// Optional end-of-speech silence timeout hint. Must be strictly positive when set.
  std::optional<std::chrono::milliseconds> silence_timeout;

  bool operator==(const RecognitionOptions&) const = default;
};

/// @brief An alternative transcript hypothesis ranked below the primary result.
struct RecognitionAlternative {
  /// UTF-8 candidate transcript text.
  std::string text;
  /// Normalized confidence score in [0.0, 1.0], or empty when not reported by the backend.
  std::optional<float> confidence;

  bool operator==(const RecognitionAlternative&) const = default;
};

/// @brief Optional word- or token-level timing metadata inside RecognitionResult::text.
struct RecognitionWordTiming {
  /// Inclusive starting UTF-8 byte offset within RecognitionResult::text.
  std::size_t utf8_offset = 0;
  /// Length in UTF-8 bytes of the token substring within RecognitionResult::text.
  std::size_t utf8_length = 0;
  /// Elapsed time from the start of the recognition session or segment.
  std::chrono::milliseconds timestamp{0};
  /// Spoken duration of this token.
  std::chrono::milliseconds duration{0};
  /// Optional per-token confidence in [0.0, 1.0].
  std::optional<float> confidence;

  bool operator==(const RecognitionWordTiming&) const = default;
};

/// @brief An interim or finalized transcript delivered during a recognition session.
///
/// Interim updates belonging to the same utterance share the same segment_id and supersede earlier interim text for
/// that segment. Once is_final is true, the segment text is committed and subsequent speech advances segment_id.
struct RecognitionResult {
  /// Monotonic segment identifier within the current RecognitionSession.
  std::uint64_t segment_id = 0;
  /// False for streaming interim hypotheses; true once this segment is finalized.
  bool is_final = false;
  /// Best UTF-8 transcript for this segment.
  std::string text;
  /// Optional normalized confidence score in [0.0, 1.0].
  std::optional<float> confidence;
  /// Additional ranked alternatives when RecognitionOptions::max_alternatives > 1 and supplied by the backend.
  std::vector<RecognitionAlternative> alternatives;
  /// Word-level timing entries when supplied by the backend (for example on Apple Speech).
  std::vector<RecognitionWordTiming> timings;

  bool operator==(const RecognitionResult&) const = default;
};

/// @brief Observable lifecycle phase of an active or completed speech recognition session.
enum class RecognitionState {
  /// Recognition engine and microphone input are initializing.
  Starting,
  /// Microphone capture and streaming recognition are active.
  Listening,
  /// Audio input has stopped via FinishAsync() and the engine is flushing any remaining final transcript.
  Finalizing,
  /// The session ended cleanly, was stopped by the caller, was canceled, or was interrupted.
  Stopped,
  /// The session terminated with an operational error reported through RecognitionCallbacks::on_ended.
  Failed,
};

/// @brief Terminal reason explaining why a speech recognition session ended.
enum class RecognitionEndReason {
  /// Recognition finished naturally (for example after a single utterance completed).
  Completed,
  /// The caller requested a graceful stop via RecognitionSession::FinishAsync().
  StoppedByCaller,
  /// The caller explicitly canceled the session via RecognitionSession::CancelAsync().
  Cancelled,
  /// Recognition was interrupted by the system (such as audio focus loss or application backgrounding).
  Interrupted,
  /// Recognition failed; inspect RecognitionEnded::error for the portable category and diagnostic.
  Failed,
};

/// @brief Terminal notification delivered once when a recognition session reaches Stopped or Failed.
struct RecognitionEnded {
  /// Reason the session ended.
  RecognitionEndReason reason = RecognitionEndReason::Completed;
  /// Error details when reason is Failed or Interrupted; empty for normal completion or cancellation.
  std::optional<SpeechError> error;

  bool operator==(const RecognitionEnded&) const = default;
};

/// @brief Application-thread callbacks receiving streaming recognition updates and terminal status.
///
/// Every populated callback is marshaled to and invoked on the owning application thread. Destroying the
/// RecognitionSession handle suppresses further callback delivery immediately.
struct RecognitionCallbacks {
  /// Invoked when the session transitions to a new RecognitionState.
  std::function<void(RecognitionState)> on_state_changed;
  /// Invoked for each streaming interim hypothesis and finalized segment.
  std::function<void(const RecognitionResult&)> on_result;
  /// Invoked with a normalized microphone level in [0.0, 1.0] when monitor_audio_level is enabled and supported.
  std::function<void(float)> on_audio_level;
  /// Invoked at most once when the session ends. Not invoked if the session handle is destroyed without CancelAsync().
  std::function<void(const RecognitionEnded&)> on_ended;
};

/// @brief Exclusive, move-only handle owning one active streaming speech recognition session.
///
/// Obtain a handle from SpeechRecognizer::StartAsync(). Call FinishAsync() for a graceful stop that flushes any
/// pending final transcript, or CancelAsync() to abort immediately. Destroying a live handle initiates non-blocking
/// cancellation and suppresses subsequent callbacks.
/// @see SpeechRecognizer::StartAsync()
class RecognitionSession final {
public:
  RecognitionSession() noexcept = default;
  RecognitionSession(RecognitionSession&& other) noexcept;
  RecognitionSession& operator=(RecognitionSession&& other) noexcept;
  RecognitionSession(const RecognitionSession&) = delete;
  RecognitionSession& operator=(const RecognitionSession&) = delete;
  ~RecognitionSession();

  /// @brief Returns the latest published lifecycle state of this session.
  /// @return Current RecognitionState, or RecognitionState::Stopped for an empty or moved-from handle.
  RecognitionState State() const noexcept;

  /// @brief Stops capturing new audio and allows the recognizer to emit any remaining final transcript.
  ///
  /// Transitions the session to RecognitionState::Finalizing while waiting for the platform engine to flush its final
  /// segment and invoke RecognitionCallbacks::on_ended with RecognitionEndReason::StoppedByCaller.
  /// @return A lazy Task yielding success once the stop request settles, or SpeechErrorCode::Closed for a moved-from
  /// handle.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<void>> FinishAsync() const;

  /// @brief Immediately aborts recognition, suppresses further result callbacks, and releases microphone capture.
  ///
  /// Invokes RecognitionCallbacks::on_ended with RecognitionEndReason::Cancelled if the session has not already ended.
  /// Repeated calls and calls on an empty handle complete without effect.
  /// @return A lazy Task that completes once cancellation has been initiated on the application thread.
  /// @pre Await on the owning application thread.
  Task<void> CancelAsync() const;

private:
  explicit RecognitionSession(std::shared_ptr<detail::RecognitionSessionState> state);
  std::shared_ptr<detail::RecognitionSessionState> state_;
  friend class detail::SpeechService;
};

/// @brief Application service for native streaming speech recognition (STT).
///
/// Acquire through UseService<SpeechRecognizer>() after registering Install() in AppOptions::application_hooks.
/// All methods return lazy Tasks to await on the owning application thread. At most one RecognitionSession may be
/// active at a time per application runtime.
///
/// @code{.cpp}
/// #include <huxerui/speech.h>
///
/// using namespace huxerui;
/// using namespace huxerui::speech;
///
/// Task<void> StartDictation(State<std::string> draft) {
///   auto recognizer = UseService<SpeechRecognizer>();
///   auto access = co_await recognizer->RequestAccessAsync();
///   if (!access.Succeeded() || !access.Value().Ready()) co_return;
///
///   auto started = co_await recognizer->StartAsync(
///       {.interim_results = true, .continuous = false},
///       {.on_result = [draft](const RecognitionResult& r) { draft = r.text; }});
///   if (started.Succeeded()) {
///     auto session = std::move(started).Value();
///     co_await Delay(5s);
///     const auto finished = co_await session.FinishAsync();
///     if (!finished.Succeeded()) co_return;
///   }
/// }
/// @endcode
/// @see RecognitionSession, SpeechSynthesizer, Install()
class SpeechRecognizer final {
public:
  /// @brief Queries native recognition capabilities, offline support, and enumerable locales without prompting.
  /// @return A lazy Task yielding a RecognitionCapabilities snapshot, or a SpeechError (such as Closed after shutdown).
  /// Unsupported platforms succeed with RecognitionCapabilities::available set to false.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<RecognitionCapabilities>> QueryCapabilitiesAsync() const;

  /// @brief Queries availability and on-device offline support for one BCP-47 locale tag.
  /// @param locale Non-empty BCP-47 locale tag, such as "en-US" or "zh-CN".
  /// @return A lazy Task yielding LocaleInfo on success, InvalidArgument for a malformed tag, Unavailable when the
  /// locale is not supported, or Unsupported on platforms without native STT.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<LocaleInfo>> QueryLocaleAsync(std::string locale) const;

  /// @brief Checks microphone and native speech recognition authorization states without displaying system UI.
  /// @return A lazy Task yielding the current RecognitionAccess snapshot, or a SpeechError on failure.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<RecognitionAccess>> CheckAccessAsync() const;

  /// @brief Requests any missing platform permissions required for speech recognition.
  ///
  /// On iOS and macOS, prompts for both microphone capture and SFSpeechRecognizer authorization when Info.plist
  /// declares NSMicrophoneUsageDescription and NSSpeechRecognitionUsageDescription (returning ConfigurationMissing
  /// if either key is absent). On Android, obtain Permission::Microphone through ApplicationHandle first.
  /// @return A lazy Task yielding the updated RecognitionAccess snapshot, or a SpeechError on failure or
  /// misconfiguration.
  /// @pre Launch from a user action on the owning application thread.
  Task<SpeechResult<RecognitionAccess>> RequestAccessAsync() const;

  /// @brief Starts an exclusive streaming speech recognition session.
  /// @param options Recognition locale, streaming, offline policy, and optional biasing hints.
  /// @param callbacks Application-thread callbacks for state transitions, interim/final transcripts, audio levels, and
  /// session completion.
  /// @return A lazy Task yielding an owning RecognitionSession on success, Busy if another session is active,
  /// InvalidArgument for invalid options, PermissionRequired/PermissionDenied if unauthorized, NetworkRequired when
  /// OfflinePolicy::RequireOnDevice cannot be satisfied, or Unsupported/Unavailable when the backend is absent.
  /// @pre Launch from a user action on the owning application thread.
  Task<SpeechResult<RecognitionSession>> StartAsync(
      RecognitionOptions options = {}, RecognitionCallbacks callbacks = {}) const;

private:
  explicit SpeechRecognizer(const std::shared_ptr<detail::SpeechService>& service);
  std::weak_ptr<detail::SpeechService> service_;
  friend class detail::SpeechService;
  friend void Install(ApplicationContext& context);
};

/// @brief Quality tier reported by the platform for a synthesis voice.
enum class VoiceQuality {
  /// The backend does not report voice quality metadata.
  Unknown,
  /// Standard built-in system voice quality.
  Default,
  /// Higher-fidelity compact or downloaded enhanced voice.
  Enhanced,
  /// Highest-fidelity neural or studio-grade system voice where supported.
  Premium,
};

/// @brief Voice gender metadata when reported by the platform.
enum class VoiceGender {
  /// Gender is not specified or not exposed by the backend.
  Unspecified,
  Female,
  Male,
  Neutral,
};

/// @brief Metadata describing one available system text-to-speech voice.
struct VoiceInfo {
  /// Stable opaque platform identifier to pass into UtteranceRequest::voice_id.
  std::string id;
  /// Human-readable display name reported by the platform.
  std::string name;
  /// BCP-47 locale tag spoken by this voice, such as "zh-CN" or "en-US".
  std::string locale;
  /// Platform-reported voice quality tier.
  VoiceQuality quality = VoiceQuality::Default;
  /// Platform-reported voice gender metadata.
  VoiceGender gender = VoiceGender::Unspecified;
  /// True if this voice is the current platform default voice.
  bool is_default = false;
  /// False when the voice synthesizes locally on-device; true when network access is required.
  bool requires_network = false;

  bool operator==(const VoiceInfo&) const = default;
};

/// @brief Snapshot of native text-to-speech capabilities on the current platform.
///
/// Inspect supports_pause before displaying pause/resume controls; Android TextToSpeech reports false and rejects
/// PauseAsync()/ResumeAsync() with SpeechErrorCode::Unsupported.
struct SynthesisCapabilities {
  /// True when a usable native text-to-speech engine is available.
  bool available = false;
  /// True when mid-utterance PauseAsync() and ResumeAsync() are natively supported.
  bool supports_pause = false;
  /// True when UtteranceCallbacks::on_progress can report word or range progress offsets.
  bool supports_word_progress = false;
  /// True when UtteranceRequest::pitch adjustments are supported.
  bool supports_pitch = false;
  /// True when UtteranceRequest::rate adjustments are supported.
  bool supports_rate = false;
  /// Identifier of the platform default voice when known, or empty when unspecified.
  std::string default_voice_id;

  bool operator==(const SynthesisCapabilities&) const = default;
};

/// @brief Monotonic identifier assigned to an admitted text-to-speech utterance.
///
/// Returned by SpeechSynthesizer::EnqueueAsync() and carried by SpeechProgress and UtteranceOutcome to correlate
/// callbacks or cancel a specific queued or active utterance with SpeechSynthesizer::CancelAsync().
struct UtteranceId {
  /// Library-assigned positive identifier. Zero denotes no utterance.
  std::uint64_t value = 0;

  bool operator==(const UtteranceId&) const = default;
};

/// @brief Queue insertion policy for submitting a new text-to-speech utterance.
enum class QueueMode {
  /// Immediately interrupt active speech and clear all queued utterances before speaking this request.
  Interrupt,
  /// Append this utterance to the tail of the playback queue to speak sequentially after earlier items.
  Append,
};

/// @brief Parameters controlling one text-to-speech utterance.
///
/// Speaking rate and pitch use portable linear multipliers mapped to each platform's native scale.
/// @code{.cpp}
/// using namespace huxerui::speech;
///
/// UtteranceRequest request{
///     .text = "Hello from HuxerUI Speech.",
///     .locale = "en-US",
///     .rate = 1.15F,
///     .pitch = 1.0F,
///     .volume = 0.9F,
///     .queue_mode = QueueMode::Append,
/// };
/// @endcode
struct UtteranceRequest {
  /// Non-empty UTF-8 plain text to synthesize. Empty text fails with SpeechErrorCode::InvalidArgument.
  std::string text;
  /// Optional BCP-47 locale tag. Ignored when voice_id is explicitly supplied.
  std::optional<std::string> locale;
  /// Optional voice identifier obtained from SpeechSynthesizer::ListVoicesAsync().
  std::optional<std::string> voice_id;
  /// Normalized speaking rate multiplier where 1.0 is normal speed. Must be finite and within [0.25, 4.0].
  float rate = 1.0F;
  /// Normalized pitch multiplier where 1.0 is normal pitch. Must be finite and within [0.5, 2.0].
  float pitch = 1.0F;
  /// Output gain where 0.0 is silent and 1.0 is full volume. Must be finite and within [0.0, 1.0].
  float volume = 1.0F;
  /// Whether this utterance interrupts current speech or appends to the playback queue.
  QueueMode queue_mode = QueueMode::Interrupt;
  /// When true, avoid or reject voices whose VoiceInfo::requires_network flag is true.
  bool require_offline = false;

  bool operator==(const UtteranceRequest&) const = default;
};

/// @brief Word- or range-level playback progress within an active text-to-speech utterance.
///
/// Platform backends convert native UTF-16 code-unit offsets into exact UTF-8 byte boundaries in UtteranceRequest::text.
struct SpeechProgress {
  /// Identifier of the active utterance reporting progress.
  UtteranceId id;
  /// Inclusive starting UTF-8 byte offset within UtteranceRequest::text.
  std::size_t utf8_offset = 0;
  /// Length in UTF-8 bytes of the spoken word or range, or 0 when the platform reports only the start position.
  std::size_t utf8_length = 0;
  /// Elapsed playback time since utterance start, when supplied by the platform.
  std::optional<std::chrono::milliseconds> elapsed;

  bool operator==(const SpeechProgress&) const = default;
};

/// @brief Terminal reason why a queued or active text-to-speech utterance ended.
enum class UtteranceEndReason {
  /// The entire utterance finished speaking naturally.
  Completed,
  /// Playback was interrupted by a QueueMode::Interrupt request, StopAsync(), or a system audio interruption.
  Interrupted,
  /// The utterance was canceled via CancelAsync(), Task cancellation of SpeakAsync(), or service shutdown.
  Cancelled,
  /// Synthesis or playback failed; inspect UtteranceOutcome::error for diagnostic details.
  Failed,
};

/// @brief Terminal outcome reported once for each admitted text-to-speech utterance.
struct UtteranceOutcome {
  /// Identifier of the finished utterance.
  UtteranceId id;
  /// Reason playback ended.
  UtteranceEndReason reason = UtteranceEndReason::Completed;
  /// Operational error details when reason is Failed; empty otherwise.
  std::optional<SpeechError> error;

  bool operator==(const UtteranceOutcome&) const = default;
};

/// @brief Observable playback state of the application's SpeechSynthesizer.
enum class SynthesisState {
  /// No utterance is currently active or queued for playback.
  Idle,
  /// An utterance is actively being synthesized or spoken.
  Speaking,
  /// Playback of the active utterance is paused.
  Paused,
};

/// @brief Application-thread lifecycle and progress callbacks for one submitted TTS utterance.
struct UtteranceCallbacks {
  /// Invoked when audio output for this utterance begins.
  std::function<void(UtteranceId)> on_start;
  /// Invoked with UTF-8 word/range progress as playback advances when supported by the platform.
  std::function<void(const SpeechProgress&)> on_progress;
  /// Invoked when playback of this utterance enters the paused state.
  std::function<void(UtteranceId)> on_pause;
  /// Invoked when playback resumes after a pause.
  std::function<void(UtteranceId)> on_resume;
  /// Invoked exactly once when the utterance completes, is interrupted, is canceled, or fails.
  std::function<void(const UtteranceOutcome&)> on_finish;
};

/// @brief Application service for native text-to-speech (TTS) synthesis and playback control.
///
/// Acquire through UseService<SpeechSynthesizer>() after registering Install() in AppOptions::application_hooks.
/// Utterances submitted with QueueMode::Append play in FIFO order; QueueMode::Interrupt immediately interrupts any
/// active utterance and flushes pending items before starting the new request.
///
/// @code{.cpp}
/// #include <huxerui/speech.h>
///
/// using namespace huxerui;
/// using namespace huxerui::speech;
///
/// Task<void> ReadReplyAsync(std::string sentence, State<std::size_t> highlight_offset) {
///   auto synthesizer = UseService<SpeechSynthesizer>();
///   auto outcome = co_await synthesizer->SpeakAsync(
///       {.text = std::move(sentence), .rate = 1.0F, .queue_mode = QueueMode::Append},
///       {.on_progress = [highlight_offset](const SpeechProgress& p) {
///         highlight_offset = p.utf8_offset;
///       }});
///   if (!outcome.Succeeded()) co_return;
/// }
/// @endcode
/// @see UtteranceRequest, SpeechRecognizer, Install()
class SpeechSynthesizer final {
public:
  /// @brief Queries native text-to-speech capabilities without starting audio playback.
  /// @return A lazy Task yielding a SynthesisCapabilities snapshot, or a SpeechError on failure.
  /// Unsupported or unconfigured platforms succeed with SynthesisCapabilities::available set to false.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<SynthesisCapabilities>> QueryCapabilitiesAsync() const;

  /// @brief Lists available system synthesis voices, optionally filtered by a BCP-47 locale prefix.
  /// @param locale_filter Optional BCP-47 tag prefix such as "zh", "en", or "en-US". Matching is case-insensitive and
  /// aligns on subtag boundaries ("en" matches "en-US" but not "eng"). Omit to return all voices.
  /// @return A lazy Task yielding matching VoiceInfo entries, an empty list when none match or TTS is unavailable,
  /// or InvalidArgument if locale_filter is malformed.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<std::vector<VoiceInfo>>> ListVoicesAsync(
      std::optional<std::string> locale_filter = std::nullopt) const;

  /// @brief Validates and enqueues an utterance, resolving immediately upon admission.
  ///
  /// Preferred for streaming sentence-by-sentence playback (for example consuming incremental agent output with
  /// QueueMode::Append). Observe playback progress and completion through callbacks.
  /// @param request Text, voice/locale selection, speaking parameters, and queue mode.
  /// @param callbacks Optional application-thread lifecycle and progress callbacks for this utterance.
  /// @return A lazy Task yielding the assigned UtteranceId once admitted, InvalidArgument for invalid parameters,
  /// Unavailable if TTS is absent, or Closed after shutdown.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<UtteranceId>> EnqueueAsync(
      UtteranceRequest request, UtteranceCallbacks callbacks = {}) const;

  /// @brief Submits an utterance and awaits its terminal UtteranceOutcome.
  ///
  /// Canceling the awaiting Task cancels the utterance if it is still queued or speaking and suppresses Task delivery.
  /// Any supplied callbacks still fire on the application thread while the utterance is active.
  /// @param request Text, voice/locale selection, speaking parameters, and queue mode.
  /// @param callbacks Optional application-thread callbacks invoked alongside awaiting completion.
  /// @return A lazy Task yielding the terminal UtteranceOutcome on admission, or an admission SpeechError.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<UtteranceOutcome>> SpeakAsync(
      UtteranceRequest request, UtteranceCallbacks callbacks = {}) const;

  /// @brief Pauses playback of the active utterance when supported by the platform.
  /// @return A lazy Task yielding success, or SpeechErrorCode::Unsupported on platforms without native pause support
  /// (such as Android TextToSpeech).
  /// @pre Await on the owning application thread.
  Task<SpeechResult<void>> PauseAsync() const;

  /// @brief Resumes playback after PauseAsync().
  /// @return A lazy Task yielding success, or SpeechErrorCode::Unsupported on platforms without native resume support.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<void>> ResumeAsync() const;

  /// @brief Immediately interrupts any active utterance and clears all queued utterances.
  ///
  /// Every interrupted active or queued utterance receives UtteranceEndReason::Interrupted through its callback and
  /// any awaiting SpeakAsync() Task.
  /// @return A lazy Task that completes once playback stop and queue cleanup have been initiated.
  /// @pre Await on the owning application thread.
  Task<void> StopAsync() const;

  /// @brief Cancels one specific active or queued utterance without discarding unrelated queued items.
  ///
  /// If id refers to the currently active utterance, stops it with UtteranceEndReason::Cancelled and immediately
  /// advances the queue to the next item. If id is queued, removes it with UtteranceEndReason::Cancelled. If id already
  /// finished, completes with success as a no-op.
  /// @param id UtteranceId returned by EnqueueAsync().
  /// @return A lazy Task yielding success, InvalidArgument if id is zero or unknown, or Closed after shutdown.
  /// @pre Await on the owning application thread.
  Task<SpeechResult<void>> CancelAsync(UtteranceId id) const;

  /// @brief Returns the latest published playback state of the synthesizer.
  /// @return Current SynthesisState, or SynthesisState::Idle after service shutdown.
  SynthesisState State() const noexcept;

private:
  explicit SpeechSynthesizer(const std::shared_ptr<detail::SpeechService>& service);
  std::weak_ptr<detail::SpeechService> service_;
  friend class detail::SpeechService;
  friend void Install(ApplicationContext& context);
};

/// @brief Installs SpeechRecognizer and SpeechSynthesizer services and registers the platform speech backend.
///
/// Platform speech engines and audio resources are acquired lazily on first use. Application backgrounding interrupts
/// active recognition sessions, and application shutdown stops active recognition and synthesis cleanly.
/// @param context Installation context borrowed during application hook execution.
/// @pre Register once in AppOptions::application_hooks.
/// @code{.cpp}
/// #include <huxerui/huxerui.h>
/// #include <huxerui/speech.h>
///
/// using namespace huxerui;
///
/// View App() {
///   return Text("Speech");
/// }
///
/// const Application application{
///     App,
///     {.application_hooks = {huxerui::speech::Install}},
/// };
/// @endcode
void Install(ApplicationContext& context);

} // namespace huxerui::speech
