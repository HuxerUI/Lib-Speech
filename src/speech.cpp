#include <huxerui/speech.h>

#include "platform_speech.h"
#include "speech_utf.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <stdexcept>
#include <utility>

namespace huxerui::speech {
namespace detail {

namespace {

SpeechError MakeError(SpeechErrorCode code, std::string message, std::string platform_code = {}) {
  return SpeechError{code, std::move(message), std::move(platform_code)};
}

SpeechError ClosedError() {
  return MakeError(SpeechErrorCode::Closed, "The speech service is closed");
}

} // namespace

class RecognitionSessionState final
    : public PlatformRecognitionSink,
      public std::enable_shared_from_this<RecognitionSessionState> {
public:
  RecognitionSessionState(
      std::weak_ptr<SpeechService> service,
      SpeechDispatcher dispatcher,
      RecognitionCallbacks callbacks)
      : service_(std::move(service)),
        dispatcher_(std::move(dispatcher)),
        callbacks_(std::move(callbacks)) {}

  void AttachPlatform(std::shared_ptr<PlatformRecognitionSession> platform_session) {
    platform_session_ = std::move(platform_session);
  }

  RecognitionState State() const noexcept {
    return state_.load(std::memory_order_acquire);
  }

  void SetStateOnUi(RecognitionState next) {
    if (ended_ || suppressed_) {
      return;
    }
    const auto previous = state_.exchange(next, std::memory_order_acq_rel);
    if (previous != next && callbacks_.on_state_changed) {
      callbacks_.on_state_changed(next);
    }
  }

  void OnStateChanged(RecognitionState state) override {
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), state] {
      if (const auto locked = self.lock()) {
        locked->SetStateOnUi(state);
      }
    });
  }

  void OnResult(RecognitionResult result) override {
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), result = std::move(result)]() mutable {
      if (const auto locked = self.lock()) {
        if (!locked->ended_ && !locked->suppressed_ && locked->callbacks_.on_result) {
          locked->callbacks_.on_result(result);
        }
      }
    });
  }

  void OnAudioLevel(float level) override {
    const float clamped = std::clamp(level, 0.0F, 1.0F);
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), clamped] {
      if (const auto locked = self.lock()) {
        if (!locked->ended_ && !locked->suppressed_ && locked->callbacks_.on_audio_level) {
          locked->callbacks_.on_audio_level(clamped);
        }
      }
    });
  }

  void OnEnded(RecognitionEnded ended) override {
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), ended = std::move(ended)]() mutable {
      if (const auto locked = self.lock()) {
        locked->CompleteEndedOnUi(std::move(ended));
      }
    });
  }

  Task<SpeechResult<void>> FinishAsync() {
    auto self = shared_from_this();
    return AwaitCallback<SpeechResult<void>>(
        [self = std::move(self)](CallbackCompletion<SpeechResult<void>> completion) -> std::function<void()> {
          if (self->ended_ || self->suppressed_) {
            completion.Complete(SpeechResult<void>::Success());
            return {};
          }
          if (!self->platform_session_) {
            completion.Complete(SpeechResult<void>::Failure(ClosedError()));
            return {};
          }
          const auto current = self->state_.load(std::memory_order_acquire);
          if (current == RecognitionState::Starting || current == RecognitionState::Listening) {
            self->SetStateOnUi(RecognitionState::Finalizing);
          }
          try {
            self->platform_session_->Finish(completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<void>::Failure(MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  void CancelOnUi(RecognitionEndReason reason, bool notify_callback, std::optional<SpeechError> error = std::nullopt);

  void CancelFromDestructor() noexcept;

private:
  void CompleteEndedOnUi(RecognitionEnded ended);
  void ReleaseFromService();

  std::weak_ptr<SpeechService> service_;
  SpeechDispatcher dispatcher_;
  RecognitionCallbacks callbacks_;
  std::shared_ptr<PlatformRecognitionSession> platform_session_;
  std::atomic<RecognitionState> state_{RecognitionState::Starting};
  bool ended_ = false;
  bool suppressed_ = false;
};

struct QueuedUtterance {
  UtteranceId id;
  UtteranceRequest request;
  UtteranceCallbacks callbacks;
  std::optional<CallbackCompletion<SpeechResult<UtteranceOutcome>>> wait_completion;
  bool started = false;
  bool finished = false;
};

class SpeechService final
    : public PlatformUtteranceSink,
      public std::enable_shared_from_this<SpeechService> {
public:
  SpeechService(TaskScope tasks, std::shared_ptr<PlatformSpeechBackend> explicit_backend = {})
      : dispatcher_(std::move(tasks)),
        backend_(std::move(explicit_backend)) {}

  ~SpeechService() override {
    Shutdown();
  }

  static std::shared_ptr<SpeechRecognizer> MakeRecognizer(const std::shared_ptr<SpeechService>& service) {
    return std::shared_ptr<SpeechRecognizer>(new SpeechRecognizer(service));
  }

  static std::shared_ptr<SpeechSynthesizer> MakeSynthesizer(const std::shared_ptr<SpeechService>& service) {
    return std::shared_ptr<SpeechSynthesizer>(new SpeechSynthesizer(service));
  }

  void Shutdown() noexcept {
    if (closed_) {
      return;
    }
    closed_ = true;
    recognition_starting_ = false;
    if (const auto session = std::exchange(active_recognition_, {})) {
      session->CancelOnUi(RecognitionEndReason::Cancelled, false);
    }
    StopAllSynthesisOnUi(UtteranceEndReason::Cancelled);
    if (backend_) {
      backend_->Shutdown();
      backend_.reset();
    }
  }

  void OnBackgrounded() {
    if (closed_) {
      return;
    }
    if (const auto session = active_recognition_) {
      session->CancelOnUi(
          RecognitionEndReason::Interrupted,
          true,
          MakeError(SpeechErrorCode::Interrupted, "Recognition interrupted when application entered background"));
    }
  }

  void ReleaseRecognitionSession(const RecognitionSessionState* session) {
    if (active_recognition_.get() == session) {
      active_recognition_.reset();
    }
  }

  Task<SpeechResult<RecognitionCapabilities>> QueryRecognitionCapabilitiesAsync() {
    auto self = shared_from_this();
    return AwaitCallback<SpeechResult<RecognitionCapabilities>>(
        [self = std::move(self)](CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion)
            -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<RecognitionCapabilities>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().QueryRecognitionCapabilities(completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<RecognitionCapabilities>::Failure(
                MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  Task<SpeechResult<LocaleInfo>> QueryLocaleAsync(std::string locale) {
    if (!IsValidBcp47Hint(locale)) {
      co_return SpeechResult<LocaleInfo>::Failure(
          MakeError(SpeechErrorCode::InvalidArgument, "Invalid BCP-47 locale tag"));
    }
    auto self = shared_from_this();
    co_return co_await AwaitCallback<SpeechResult<LocaleInfo>>(
        [self = std::move(self), locale = std::move(locale)](
            CallbackCompletion<SpeechResult<LocaleInfo>> completion) mutable -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<LocaleInfo>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().QueryLocale(std::move(locale), completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<LocaleInfo>::Failure(
                MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  Task<SpeechResult<RecognitionAccess>> CheckAccessAsync() {
    auto self = shared_from_this();
    return AwaitCallback<SpeechResult<RecognitionAccess>>(
        [self = std::move(self)](CallbackCompletion<SpeechResult<RecognitionAccess>> completion)
            -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<RecognitionAccess>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().CheckRecognitionAccess(completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<RecognitionAccess>::Failure(
                MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  Task<SpeechResult<RecognitionAccess>> RequestAccessAsync() {
    auto self = shared_from_this();
    return AwaitCallback<SpeechResult<RecognitionAccess>>(
        [self = std::move(self)](CallbackCompletion<SpeechResult<RecognitionAccess>> completion)
            -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<RecognitionAccess>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().RequestRecognitionAccess(completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<RecognitionAccess>::Failure(
                MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  Task<SpeechResult<RecognitionSession>> StartRecognitionAsync(
      RecognitionOptions options, RecognitionCallbacks callbacks) {
    if (const auto invalid = ValidateRecognitionOptions(options)) {
      co_return SpeechResult<RecognitionSession>::Failure(*invalid);
    }
    if (closed_) {
      co_return SpeechResult<RecognitionSession>::Failure(ClosedError());
    }
    if (recognition_starting_ || active_recognition_) {
      co_return SpeechResult<RecognitionSession>::Failure(
          MakeError(SpeechErrorCode::Busy, "A speech recognition session is already active"));
    }

    auto session_state = std::make_shared<RecognitionSessionState>(
        weak_from_this(), dispatcher_, std::move(callbacks));
    recognition_starting_ = true;

    struct StartGuard {
      std::weak_ptr<SpeechService> service;
      bool armed = true;
      ~StartGuard() {
        if (armed) {
          if (const auto locked = service.lock()) {
            locked->recognition_starting_ = false;
          }
        }
      }
    } guard{weak_from_this(), true};

    auto self = shared_from_this();
    auto platform_result = co_await AwaitCallback<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>>(
        [self, options = std::move(options), session_state](
            CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) mutable
            -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().StartRecognition(std::move(options), session_state, completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
                MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return [session_state] {
            session_state->CancelFromDestructor();
          };
        });

    guard.armed = false;
    recognition_starting_ = false;

    if (closed_) {
      if (platform_result.Succeeded() && platform_result.Value()) {
        platform_result.Value()->Cancel();
      }
      co_return SpeechResult<RecognitionSession>::Failure(ClosedError());
    }
    if (!platform_result.Succeeded()) {
      co_return SpeechResult<RecognitionSession>::Failure(std::move(platform_result).Error());
    }
    auto platform_session = std::move(platform_result).Value();
    if (!platform_session) {
      co_return SpeechResult<RecognitionSession>::Failure(
          MakeError(SpeechErrorCode::Failed, "Platform backend returned an empty recognition session"));
    }

    session_state->AttachPlatform(std::move(platform_session));
    active_recognition_ = session_state;
    co_return SpeechResult<RecognitionSession>::Success(RecognitionSession(std::move(session_state)));
  }

  SynthesisState GetSynthesisState() const noexcept {
    return synthesis_state_.load(std::memory_order_acquire);
  }

  Task<SpeechResult<SynthesisCapabilities>> QuerySynthesisCapabilitiesAsync() {
    auto self = shared_from_this();
    return AwaitCallback<SpeechResult<SynthesisCapabilities>>(
        [self = std::move(self)](CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion)
            -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<SynthesisCapabilities>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().QuerySynthesisCapabilities(completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<SynthesisCapabilities>::Failure(
                MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  Task<SpeechResult<std::vector<VoiceInfo>>> ListVoicesAsync(std::optional<std::string> locale_filter) {
    if (locale_filter && !locale_filter->empty() && !IsValidBcp47Hint(*locale_filter)) {
      co_return SpeechResult<std::vector<VoiceInfo>>::Failure(
          MakeError(SpeechErrorCode::InvalidArgument, "Invalid BCP-47 locale filter"));
    }
    auto self = shared_from_this();
    co_return co_await AwaitCallback<SpeechResult<std::vector<VoiceInfo>>>(
        [self = std::move(self), filter = std::move(locale_filter)](
            CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) mutable
            -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().ListVoices(std::move(filter), completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Failure(
                MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  Task<SpeechResult<UtteranceId>> EnqueueAsync(UtteranceRequest request, UtteranceCallbacks callbacks) {
    if (const auto invalid = ValidateUtteranceRequest(request)) {
      co_return SpeechResult<UtteranceId>::Failure(*invalid);
    }
    if (closed_) {
      co_return SpeechResult<UtteranceId>::Failure(ClosedError());
    }
    auto caps = co_await QuerySynthesisCapabilitiesAsync();
    if (!caps.Succeeded()) {
      co_return SpeechResult<UtteranceId>::Failure(std::move(caps).Error());
    }
    if (!caps.Value().available) {
      co_return SpeechResult<UtteranceId>::Failure(
          MakeError(SpeechErrorCode::Unavailable, "Text-to-speech is not available on this platform"));
    }
    if (closed_) {
      co_return SpeechResult<UtteranceId>::Failure(ClosedError());
    }
    const auto id = EnqueueInternal(std::move(request), std::move(callbacks), std::nullopt);
    co_return SpeechResult<UtteranceId>::Success(id);
  }

  Task<SpeechResult<UtteranceOutcome>> SpeakAsync(UtteranceRequest request, UtteranceCallbacks callbacks) {
    if (const auto invalid = ValidateUtteranceRequest(request)) {
      co_return SpeechResult<UtteranceOutcome>::Failure(*invalid);
    }
    if (closed_) {
      co_return SpeechResult<UtteranceOutcome>::Failure(ClosedError());
    }
    auto caps = co_await QuerySynthesisCapabilitiesAsync();
    if (!caps.Succeeded()) {
      co_return SpeechResult<UtteranceOutcome>::Failure(std::move(caps).Error());
    }
    if (!caps.Value().available) {
      co_return SpeechResult<UtteranceOutcome>::Failure(
          MakeError(SpeechErrorCode::Unavailable, "Text-to-speech is not available on this platform"));
    }
    if (closed_) {
      co_return SpeechResult<UtteranceOutcome>::Failure(ClosedError());
    }

    auto self = shared_from_this();
    co_return co_await AwaitCallback<SpeechResult<UtteranceOutcome>>(
        [self = std::move(self), request = std::move(request), callbacks = std::move(callbacks)](
            CallbackCompletion<SpeechResult<UtteranceOutcome>> completion) mutable -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<UtteranceOutcome>::Failure(ClosedError()));
            return {};
          }
          const auto id = self->EnqueueInternal(std::move(request), std::move(callbacks), completion);
          return [weak = std::weak_ptr<SpeechService>(self), id] {
            if (const auto locked = weak.lock()) {
              locked->CancelUtteranceOnUi(id, UtteranceEndReason::Cancelled);
            }
          };
        });
  }

  Task<SpeechResult<void>> PauseSynthesisAsync() {
    auto self = shared_from_this();
    return AwaitCallback<SpeechResult<void>>(
        [self = std::move(self)](CallbackCompletion<SpeechResult<void>> completion) -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<void>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().PauseSynthesis(completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<void>::Failure(MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  Task<SpeechResult<void>> ResumeSynthesisAsync() {
    auto self = shared_from_this();
    return AwaitCallback<SpeechResult<void>>(
        [self = std::move(self)](CallbackCompletion<SpeechResult<void>> completion) -> std::function<void()> {
          if (self->closed_) {
            completion.Complete(SpeechResult<void>::Failure(ClosedError()));
            return {};
          }
          try {
            self->Backend().ResumeSynthesis(completion);
          } catch (const std::exception& error) {
            completion.Complete(SpeechResult<void>::Failure(MakeError(SpeechErrorCode::Failed, error.what())));
          }
          return {};
        });
  }

  Task<void> StopSynthesisAsync() {
    if (!closed_) {
      StopAllSynthesisOnUi(UtteranceEndReason::Interrupted);
    }
    co_return;
  }

  Task<SpeechResult<void>> CancelUtteranceAsync(UtteranceId id) {
    if (id.value == 0 || id.value > next_utterance_id_) {
      co_return SpeechResult<void>::Failure(
          MakeError(SpeechErrorCode::InvalidArgument, "Unknown utterance identifier"));
    }
    if (closed_) {
      co_return SpeechResult<void>::Failure(ClosedError());
    }
    CancelUtteranceOnUi(id, UtteranceEndReason::Cancelled);
    co_return SpeechResult<void>::Success();
  }

  void OnStart(UtteranceId id) override {
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), id] {
      const auto locked = self.lock();
      if (!locked || locked->closed_) {
        return;
      }
      if (!locked->active_utterance_ || locked->active_utterance_->id != id ||
          locked->active_utterance_->finished) {
        return;
      }
      locked->active_utterance_->started = true;
      locked->synthesis_state_.store(SynthesisState::Speaking, std::memory_order_release);
      if (const auto cb = locked->active_utterance_->callbacks.on_start) {
        cb(id);
      }
    });
  }

  void OnProgress(SpeechProgress progress) override {
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), progress = std::move(progress)]() mutable {
      const auto locked = self.lock();
      if (!locked || locked->closed_) {
        return;
      }
      if (!locked->active_utterance_ || locked->active_utterance_->id != progress.id ||
          locked->active_utterance_->finished) {
        return;
      }
      if (const auto cb = locked->active_utterance_->callbacks.on_progress) {
        cb(progress);
      }
    });
  }

  void OnPause(UtteranceId id) override {
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), id] {
      const auto locked = self.lock();
      if (!locked || locked->closed_) {
        return;
      }
      if (!locked->active_utterance_ || locked->active_utterance_->id != id ||
          locked->active_utterance_->finished) {
        return;
      }
      locked->synthesis_state_.store(SynthesisState::Paused, std::memory_order_release);
      if (const auto cb = locked->active_utterance_->callbacks.on_pause) {
        cb(id);
      }
    });
  }

  void OnResume(UtteranceId id) override {
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), id] {
      const auto locked = self.lock();
      if (!locked || locked->closed_) {
        return;
      }
      if (!locked->active_utterance_ || locked->active_utterance_->id != id ||
          locked->active_utterance_->finished) {
        return;
      }
      locked->synthesis_state_.store(SynthesisState::Speaking, std::memory_order_release);
      if (const auto cb = locked->active_utterance_->callbacks.on_resume) {
        cb(id);
      }
    });
  }

  void OnFinish(UtteranceOutcome outcome) override {
    auto self = weak_from_this();
    dispatcher_.Post([self = std::move(self), outcome = std::move(outcome)]() mutable {
      const auto locked = self.lock();
      if (!locked) {
        return;
      }
      if (!locked->active_utterance_ || locked->active_utterance_->id != outcome.id ||
          locked->active_utterance_->finished) {
        return;
      }
      auto entry = std::exchange(locked->active_utterance_, {});
      locked->FinishEntryOnUi(entry, std::move(outcome));
      locked->PumpSynthesisQueue();
    });
  }

private:
  PlatformSpeechBackend& Backend() {
    if (!backend_) {
      backend_ = OpenPlatformModule<std::shared_ptr<PlatformSpeechBackend>>(kPlatformModuleName);
    }
    return *backend_;
  }

  UtteranceId EnqueueInternal(
      UtteranceRequest request,
      UtteranceCallbacks callbacks,
      std::optional<CallbackCompletion<SpeechResult<UtteranceOutcome>>> wait_completion) {
    if (request.queue_mode == QueueMode::Interrupt) {
      StopAllSynthesisOnUi(UtteranceEndReason::Interrupted);
    }
    const UtteranceId id{++next_utterance_id_};
    auto entry = std::make_shared<QueuedUtterance>(QueuedUtterance{
        id,
        std::move(request),
        std::move(callbacks),
        std::move(wait_completion),
        false,
        false,
    });
    utterance_queue_.push_back(std::move(entry));
    PumpSynthesisQueue();
    return id;
  }

  void FinishEntryOnUi(const std::shared_ptr<QueuedUtterance>& entry, UtteranceOutcome outcome) {
    if (!entry || entry->finished) {
      return;
    }
    entry->finished = true;
    auto wait = std::exchange(entry->wait_completion, std::nullopt);
    auto on_finish = std::move(entry->callbacks.on_finish);
    if (on_finish) {
      on_finish(outcome);
    }
    if (wait) {
      wait->Complete(SpeechResult<UtteranceOutcome>::Success(std::move(outcome)));
    }
  }

  void StopAllSynthesisOnUi(UtteranceEndReason reason) {
    auto active = std::exchange(active_utterance_, {});
    auto queued = std::exchange(utterance_queue_, {});
    synthesis_state_.store(SynthesisState::Idle, std::memory_order_release);

    if (active && backend_) {
      backend_->StopActiveUtterance();
    }
    if (active) {
      FinishEntryOnUi(active, UtteranceOutcome{active->id, reason, std::nullopt});
    }
    for (const auto& item : queued) {
      FinishEntryOnUi(item, UtteranceOutcome{item->id, reason, std::nullopt});
    }
  }

  void CancelUtteranceOnUi(UtteranceId id, UtteranceEndReason reason) {
    if (active_utterance_ && active_utterance_->id == id) {
      auto active = std::exchange(active_utterance_, {});
      synthesis_state_.store(SynthesisState::Idle, std::memory_order_release);
      if (backend_) {
        backend_->StopActiveUtterance();
      }
      FinishEntryOnUi(active, UtteranceOutcome{id, reason, std::nullopt});
      PumpSynthesisQueue();
      return;
    }
    const auto it = std::find_if(
        utterance_queue_.begin(),
        utterance_queue_.end(),
        [id](const std::shared_ptr<QueuedUtterance>& item) { return item->id == id; });
    if (it != utterance_queue_.end()) {
      auto item = std::move(*it);
      utterance_queue_.erase(it);
      FinishEntryOnUi(item, UtteranceOutcome{id, reason, std::nullopt});
    }
  }

  void PumpSynthesisQueue() {
    if (closed_ || active_utterance_) {
      return;
    }
    if (utterance_queue_.empty()) {
      synthesis_state_.store(SynthesisState::Idle, std::memory_order_release);
      return;
    }

    auto next = std::move(utterance_queue_.front());
    utterance_queue_.pop_front();
    active_utterance_ = next;
    synthesis_state_.store(SynthesisState::Speaking, std::memory_order_release);

    const auto id = next->id;
    auto request = next->request;
    auto weak = weak_from_this();
    try {
      Backend().StartUtterance(
          id,
          std::move(request),
          shared_from_this(),
          [weak = std::move(weak), id](SpeechResult<void> started) mutable {
            const auto locked = weak.lock();
            if (!locked) {
              return;
            }
            locked->dispatcher_.Post([weak = std::weak_ptr<SpeechService>(locked),
                                      id,
                                      started = std::move(started)]() mutable {
              const auto self = weak.lock();
              if (!self) {
                return;
              }
              if (!self->active_utterance_ || self->active_utterance_->id != id ||
                  self->active_utterance_->finished) {
                return;
              }
              if (!started.Succeeded()) {
                auto failed = std::exchange(self->active_utterance_, {});
                self->FinishEntryOnUi(
                    failed, UtteranceOutcome{id, UtteranceEndReason::Failed, std::move(started).Error()});
                self->PumpSynthesisQueue();
              }
            });
          });
    } catch (const std::exception& error) {
      auto failed = std::exchange(active_utterance_, {});
      FinishEntryOnUi(
          failed,
          UtteranceOutcome{id, UtteranceEndReason::Failed, MakeError(SpeechErrorCode::Failed, error.what())});
      PumpSynthesisQueue();
    }
  }

  SpeechDispatcher dispatcher_;
  std::shared_ptr<PlatformSpeechBackend> backend_;
  bool closed_ = false;

  bool recognition_starting_ = false;
  std::shared_ptr<RecognitionSessionState> active_recognition_;

  std::uint64_t next_utterance_id_ = 0;
  std::atomic<SynthesisState> synthesis_state_{SynthesisState::Idle};
  std::shared_ptr<QueuedUtterance> active_utterance_;
  std::deque<std::shared_ptr<QueuedUtterance>> utterance_queue_;
};

void RecognitionSessionState::CancelOnUi(
    RecognitionEndReason reason, bool notify_callback, std::optional<SpeechError> error) {
  if (ended_) {
    return;
  }
  ended_ = true;
  if (!notify_callback) {
    suppressed_ = true;
  }
  const auto terminal_state =
      (reason == RecognitionEndReason::Failed) ? RecognitionState::Failed : RecognitionState::Stopped;
  const auto previous = state_.exchange(terminal_state, std::memory_order_acq_rel);

  auto platform = std::exchange(platform_session_, {});
  ReleaseFromService();
  if (platform) {
    platform->Cancel();
  }

  if (notify_callback) {
    if (previous != terminal_state && callbacks_.on_state_changed) {
      callbacks_.on_state_changed(terminal_state);
    }
    if (callbacks_.on_ended) {
      callbacks_.on_ended(RecognitionEnded{reason, std::move(error)});
    }
  }
  callbacks_ = {};
}

void RecognitionSessionState::CancelFromDestructor() noexcept {
  if (ended_) {
    return;
  }
  ended_ = true;
  suppressed_ = true;
  state_.store(RecognitionState::Stopped, std::memory_order_release);
  auto platform = std::exchange(platform_session_, {});
  ReleaseFromService();
  if (platform) {
    platform->Cancel();
  }
  callbacks_ = {};
}

void RecognitionSessionState::CompleteEndedOnUi(RecognitionEnded ended) {
  if (ended_ || suppressed_) {
    return;
  }
  ended_ = true;
  const auto terminal_state =
      (ended.reason == RecognitionEndReason::Failed) ? RecognitionState::Failed : RecognitionState::Stopped;
  const auto previous = state_.exchange(terminal_state, std::memory_order_acq_rel);
  platform_session_.reset();
  ReleaseFromService();
  if (previous != terminal_state && callbacks_.on_state_changed) {
    callbacks_.on_state_changed(terminal_state);
  }
  if (callbacks_.on_ended) {
    callbacks_.on_ended(ended);
  }
  callbacks_ = {};
}

void RecognitionSessionState::ReleaseFromService() {
  if (const auto service = service_.lock()) {
    service->ReleaseRecognitionSession(this);
  }
}

void InstallWithBackend(ApplicationContext& context, std::shared_ptr<PlatformSpeechBackend> backend) {
  auto service = std::make_shared<SpeechService>(UseApplicationTaskScope(), std::move(backend));
  auto recognizer = SpeechService::MakeRecognizer(service);
  auto synthesizer = SpeechService::MakeSynthesizer(service);
  context.Provide(service);
  context.Provide(recognizer);
  context.Provide(synthesizer);
  context.OnLifecycleChanged([weak = std::weak_ptr<SpeechService>(service)](ApplicationLifecycleState state) {
    if (state == ApplicationLifecycleState::Background) {
      if (const auto installed = weak.lock()) {
        installed->OnBackgrounded();
      }
    }
  });
}

} // namespace detail

RecognitionSession::RecognitionSession(std::shared_ptr<detail::RecognitionSessionState> state)
    : state_(std::move(state)) {}

RecognitionSession::RecognitionSession(RecognitionSession&& other) noexcept = default;

RecognitionSession& RecognitionSession::operator=(RecognitionSession&& other) noexcept {
  if (this != &other) {
    if (state_) {
      state_->CancelFromDestructor();
    }
    state_ = std::move(other.state_);
  }
  return *this;
}

RecognitionSession::~RecognitionSession() {
  if (state_) {
    state_->CancelFromDestructor();
  }
}

RecognitionState RecognitionSession::State() const noexcept {
  return state_ ? state_->State() : RecognitionState::Stopped;
}

Task<SpeechResult<void>> RecognitionSession::FinishAsync() const {
  if (!state_) {
    co_return SpeechResult<void>::Failure(detail::ClosedError());
  }
  co_return co_await state_->FinishAsync();
}

Task<void> RecognitionSession::CancelAsync() const {
  if (state_) {
    state_->CancelOnUi(RecognitionEndReason::Cancelled, true);
  }
  co_return;
}

SpeechRecognizer::SpeechRecognizer(const std::shared_ptr<detail::SpeechService>& service)
    : service_(service) {}

Task<SpeechResult<RecognitionCapabilities>> SpeechRecognizer::QueryCapabilitiesAsync() const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<RecognitionCapabilities>::Failure(detail::ClosedError());
  }
  co_return co_await service->QueryRecognitionCapabilitiesAsync();
}

Task<SpeechResult<LocaleInfo>> SpeechRecognizer::QueryLocaleAsync(std::string locale) const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<LocaleInfo>::Failure(detail::ClosedError());
  }
  co_return co_await service->QueryLocaleAsync(std::move(locale));
}

Task<SpeechResult<RecognitionAccess>> SpeechRecognizer::CheckAccessAsync() const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<RecognitionAccess>::Failure(detail::ClosedError());
  }
  co_return co_await service->CheckAccessAsync();
}

Task<SpeechResult<RecognitionAccess>> SpeechRecognizer::RequestAccessAsync() const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<RecognitionAccess>::Failure(detail::ClosedError());
  }
  co_return co_await service->RequestAccessAsync();
}

Task<SpeechResult<RecognitionSession>> SpeechRecognizer::StartAsync(
    RecognitionOptions options, RecognitionCallbacks callbacks) const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<RecognitionSession>::Failure(detail::ClosedError());
  }
  co_return co_await service->StartRecognitionAsync(std::move(options), std::move(callbacks));
}

SpeechSynthesizer::SpeechSynthesizer(const std::shared_ptr<detail::SpeechService>& service)
    : service_(service) {}

Task<SpeechResult<SynthesisCapabilities>> SpeechSynthesizer::QueryCapabilitiesAsync() const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<SynthesisCapabilities>::Failure(detail::ClosedError());
  }
  co_return co_await service->QuerySynthesisCapabilitiesAsync();
}

Task<SpeechResult<std::vector<VoiceInfo>>> SpeechSynthesizer::ListVoicesAsync(
    std::optional<std::string> locale_filter) const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<std::vector<VoiceInfo>>::Failure(detail::ClosedError());
  }
  co_return co_await service->ListVoicesAsync(std::move(locale_filter));
}

Task<SpeechResult<UtteranceId>> SpeechSynthesizer::EnqueueAsync(
    UtteranceRequest request, UtteranceCallbacks callbacks) const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<UtteranceId>::Failure(detail::ClosedError());
  }
  co_return co_await service->EnqueueAsync(std::move(request), std::move(callbacks));
}

Task<SpeechResult<UtteranceOutcome>> SpeechSynthesizer::SpeakAsync(
    UtteranceRequest request, UtteranceCallbacks callbacks) const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<UtteranceOutcome>::Failure(detail::ClosedError());
  }
  co_return co_await service->SpeakAsync(std::move(request), std::move(callbacks));
}

Task<SpeechResult<void>> SpeechSynthesizer::PauseAsync() const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<void>::Failure(detail::ClosedError());
  }
  co_return co_await service->PauseSynthesisAsync();
}

Task<SpeechResult<void>> SpeechSynthesizer::ResumeAsync() const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<void>::Failure(detail::ClosedError());
  }
  co_return co_await service->ResumeSynthesisAsync();
}

Task<void> SpeechSynthesizer::StopAsync() const {
  const auto service = service_.lock();
  if (service) {
    co_await service->StopSynthesisAsync();
  }
}

Task<SpeechResult<void>> SpeechSynthesizer::CancelAsync(UtteranceId id) const {
  const auto service = service_.lock();
  if (!service) {
    co_return SpeechResult<void>::Failure(detail::ClosedError());
  }
  co_return co_await service->CancelUtteranceAsync(id);
}

SynthesisState SpeechSynthesizer::State() const noexcept {
  const auto service = service_.lock();
  return service ? service->GetSynthesisState() : SynthesisState::Idle;
}

void Install(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<detail::PlatformSpeechBackend>>(
      detail::kPlatformModuleName, detail::CreatePlatformSpeechBackend);
  detail::InstallWithBackend(context, {});
}

} // namespace huxerui::speech
