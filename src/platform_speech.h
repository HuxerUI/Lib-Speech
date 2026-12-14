#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <huxerui/speech.h>

namespace huxerui::speech::detail {

constexpr char kPlatformModuleName[] = "org.huxerui.lib.speech";

/// Posts work safely back onto the owning HuxerUI application thread from any platform thread.
class SpeechDispatcher final {
public:
  SpeechDispatcher() = default;
  explicit SpeechDispatcher(TaskScope scope) : scope_(std::move(scope)) {}

  void Post(std::function<void()> callback) const {
    if (!callback) {
      return;
    }
    scope_.Post(std::move(callback));
  }

private:
  TaskScope scope_;
};

/// Sink receiving events from a single platform recognition session.
/// Backends may invoke these from any thread; the core marshals delivery to the application thread.
class PlatformRecognitionSink {
public:
  virtual ~PlatformRecognitionSink() = default;

  virtual void OnStateChanged(RecognitionState state) = 0;
  virtual void OnResult(RecognitionResult result) = 0;
  virtual void OnAudioLevel(float level) = 0;
  virtual void OnEnded(RecognitionEnded ended) = 0;
};

/// Exclusive platform-level recognition session owned by core RecognitionSessionState.
class PlatformRecognitionSession {
public:
  virtual ~PlatformRecognitionSession() = default;

  /// Gracefully stop capturing audio and allow pending final transcript to flush.
  virtual void Finish(CallbackCompletion<SpeechResult<void>> completion) = 0;

  /// Immediately abort capture/recognition without blocking the application thread.
  virtual void Cancel() noexcept = 0;
};

/// Sink receiving lifecycle and progress events for the single currently-playing platform utterance.
/// Backends may invoke these from any thread; the core marshals delivery to the application thread.
class PlatformUtteranceSink {
public:
  virtual ~PlatformUtteranceSink() = default;

  virtual void OnStart(UtteranceId id) = 0;
  virtual void OnProgress(SpeechProgress progress) = 0;
  virtual void OnPause(UtteranceId id) = 0;
  virtual void OnResume(UtteranceId id) = 0;
  virtual void OnFinish(UtteranceOutcome outcome) = 0;
};

/// Platform backend interface registered as a HuxerUI platform module.
///
/// The core SpeechService serializes synthesis queueing, so the backend only executes one active
/// utterance at a time. All methods are called on the application thread and must not block.
class PlatformSpeechBackend {
public:
  virtual ~PlatformSpeechBackend() = default;

  virtual void QueryRecognitionCapabilities(
      CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion) = 0;

  virtual void QueryLocale(
      std::string locale, CallbackCompletion<SpeechResult<LocaleInfo>> completion) = 0;

  virtual void CheckRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) = 0;

  virtual void RequestRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) = 0;

  virtual void StartRecognition(
      RecognitionOptions options,
      std::shared_ptr<PlatformRecognitionSink> sink,
      CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) = 0;

  virtual void QuerySynthesisCapabilities(
      CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion) = 0;

  virtual void ListVoices(
      std::optional<std::string> locale_filter,
      CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) = 0;

  /// Begins speaking a single utterance immediately (core ensures no previous utterance is running).
  /// Call `on_started(SpeechResult<void>::Success())` once accepted or Failure on startup error.
  /// If accepted, the backend must eventually emit sink->OnFinish(...) once.
  virtual void StartUtterance(
      UtteranceId id,
      UtteranceRequest request,
      std::shared_ptr<PlatformUtteranceSink> sink,
      std::function<void(SpeechResult<void>)> on_started) = 0;

  virtual void PauseSynthesis(CallbackCompletion<SpeechResult<void>> completion) = 0;
  virtual void ResumeSynthesis(CallbackCompletion<SpeechResult<void>> completion) = 0;

  /// Immediately stops the currently active utterance (if any).
  virtual void StopActiveUtterance() noexcept = 0;

  /// Releases platform resources during application shutdown.
  virtual void Shutdown() noexcept = 0;
};

/// Factory implemented by each target platform (or fallback stub).
std::shared_ptr<PlatformSpeechBackend> CreatePlatformSpeechBackend(Runtime& runtime);

/// Installs speech services backed by an explicit backend instance (used by contract tests).
void InstallWithBackend(ApplicationContext& context, std::shared_ptr<PlatformSpeechBackend> backend);

} // namespace huxerui::speech::detail
