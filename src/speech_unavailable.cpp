#include "platform_speech.h"

namespace huxerui::speech::detail {
namespace {

class UnavailableSpeechBackend final : public PlatformSpeechBackend {
public:
  void QueryRecognitionCapabilities(
      CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion) override {
    completion.Complete(SpeechResult<RecognitionCapabilities>::Success(RecognitionCapabilities{}));
  }

  void QueryLocale(
      std::string, CallbackCompletion<SpeechResult<LocaleInfo>> completion) override {
    completion.Complete(SpeechResult<LocaleInfo>::Failure(
        SpeechError{SpeechErrorCode::Unsupported, "Speech recognition is not supported on this platform"}));
  }

  void CheckRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    completion.Complete(SpeechResult<RecognitionAccess>::Success(
        RecognitionAccess{SpeechAccess::Unknown, SpeechAccess::Unknown}));
  }

  void RequestRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    completion.Complete(SpeechResult<RecognitionAccess>::Failure(
        SpeechError{SpeechErrorCode::Unsupported, "Speech recognition is not supported on this platform"}));
  }

  void StartRecognition(
      RecognitionOptions,
      std::shared_ptr<PlatformRecognitionSink>,
      CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) override {
    completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
        SpeechError{SpeechErrorCode::Unsupported, "Speech recognition is not supported on this platform"}));
  }

  void QuerySynthesisCapabilities(
      CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion) override {
    completion.Complete(SpeechResult<SynthesisCapabilities>::Success(SynthesisCapabilities{}));
  }

  void ListVoices(
      std::optional<std::string>,
      CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) override {
    completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success({}));
  }

  void StartUtterance(
      UtteranceId,
      UtteranceRequest,
      std::shared_ptr<PlatformUtteranceSink>,
      std::function<void(SpeechResult<void>)> on_started) override {
    on_started(SpeechResult<void>::Failure(
        SpeechError{SpeechErrorCode::Unsupported, "Speech synthesis is not supported on this platform"}));
  }

  void PauseSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    completion.Complete(SpeechResult<void>::Failure(
        SpeechError{SpeechErrorCode::Unsupported, "Speech synthesis is not supported on this platform"}));
  }

  void ResumeSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    completion.Complete(SpeechResult<void>::Failure(
        SpeechError{SpeechErrorCode::Unsupported, "Speech synthesis is not supported on this platform"}));
  }

  void StopActiveUtterance() noexcept override {}
  void Shutdown() noexcept override {}
};

} // namespace

std::shared_ptr<PlatformSpeechBackend> CreatePlatformSpeechBackend(Runtime&) {
  return std::make_shared<UnavailableSpeechBackend>();
}

} // namespace huxerui::speech::detail
