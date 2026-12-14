#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.Media.SpeechRecognition.h>
#include <winrt/Windows.Media.SpeechSynthesis.h>
#include <winrt/Windows.Storage.Streams.h>

#include "platform_speech.h"
#include "speech_utf.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <iomanip>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace huxerui::speech::detail {
namespace {

using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Globalization;
using namespace winrt::Windows::Media::Core;
using namespace winrt::Windows::Media::Playback;
namespace wsr = winrt::Windows::Media::SpeechRecognition;
namespace wss = winrt::Windows::Media::SpeechSynthesis;
using WinSpeechRecognizer = wsr::SpeechRecognizer;
using WinSpeechSynthesizer = wss::SpeechSynthesizer;

constexpr HRESULT kHresultPrivacyPolicyNotAccepted = static_cast<HRESULT>(0x80045509L);
constexpr HRESULT kHresultRecognizerNotFound = static_cast<HRESULT>(0x80045501L);

std::string FormatHResult(HRESULT hr) {
  std::ostringstream oss;
  oss << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0')
      << static_cast<std::uint32_t>(hr);
  return oss.str();
}

SpeechError MapWinRtError(const winrt::hresult_error& error, const char* fallback_context) {
  const HRESULT hr = static_cast<HRESULT>(error.code());
  const std::string hr_str = FormatHResult(hr);
  std::string message = winrt::to_string(error.message());
  if (message.empty()) {
    message = fallback_context;
  }

  if (hr == kHresultPrivacyPolicyNotAccepted || hr == E_ACCESSDENIED) {
    return SpeechError{
        SpeechErrorCode::PermissionDenied,
        "Windows speech recognition requires microphone access and enabling Online Speech Recognition in Windows Privacy Settings",
        hr_str};
  }
  if (hr == kHresultRecognizerNotFound) {
    return SpeechError{
        SpeechErrorCode::Unavailable,
        "No Windows speech recognizer is installed for the requested locale",
        hr_str};
  }
  return SpeechError{SpeechErrorCode::Failed, std::move(message), hr_str};
}

SpeechError MapRecognitionResultStatus(wsr::SpeechRecognitionResultStatus status) {
  switch (status) {
    case wsr::SpeechRecognitionResultStatus::MicrophoneUnavailable:
      return SpeechError{SpeechErrorCode::Unavailable, "Windows microphone is unavailable"};
    case wsr::SpeechRecognitionResultStatus::NetworkFailure:
      return SpeechError{SpeechErrorCode::NetworkFailed, "Windows speech recognition network failure"};
    case wsr::SpeechRecognitionResultStatus::TimeoutExceeded:
      return SpeechError{SpeechErrorCode::NoSpeech, "Speech recognition timed out without speech"};
    case wsr::SpeechRecognitionResultStatus::PauseLimitExceeded:
      return SpeechError{SpeechErrorCode::NoSpeech, "Speech recognition pause limit exceeded"};
    case wsr::SpeechRecognitionResultStatus::TopicLanguageNotSupported:
      return SpeechError{SpeechErrorCode::Unavailable, "Requested recognition language is not supported"};
    case wsr::SpeechRecognitionResultStatus::UserCanceled:
      return SpeechError{SpeechErrorCode::Interrupted, "Recognition canceled"};
    case wsr::SpeechRecognitionResultStatus::AudioQualityFailure:
      return SpeechError{SpeechErrorCode::NoMatch, "Audio quality was insufficient for recognition"};
    default:
      return SpeechError{SpeechErrorCode::Failed, "Windows speech recognition failed"};
  }
}

/// Dedicated MTA worker thread so WinRT speech calls never block HuxerUI's STA UI thread.
class WinRtWorker final {
public:
  WinRtWorker() : thread_([this] { Run(); }) {}

  ~WinRtWorker() {
    Stop();
  }

  void Post(std::function<void()> task) {
    if (!task) {
      return;
    }
    {
      std::scoped_lock lock(mutex_);
      if (stopping_) {
        return;
      }
      queue_.push_back(std::move(task));
    }
    cv_.notify_one();
  }

  void Stop() noexcept {
    {
      std::scoped_lock lock(mutex_);
      if (stopping_) {
        return;
      }
      stopping_ = true;
    }
    cv_.notify_one();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
      thread_.join();
    }
  }

private:
  void Run() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
        if (stopping_ && queue_.empty()) {
          break;
        }
        task = std::move(queue_.front());
        queue_.pop_front();
      }
      try {
        task();
      } catch (...) {
      }
    }
    winrt::uninit_apartment();
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> queue_;
  bool stopping_ = false;
  std::thread thread_;
};

class WinRecognitionSession final
    : public PlatformRecognitionSession,
      public std::enable_shared_from_this<WinRecognitionSession> {
public:
  WinRecognitionSession(
      std::shared_ptr<WinRtWorker> worker,
      RecognitionOptions options,
      std::shared_ptr<PlatformRecognitionSink> sink)
      : worker_(std::move(worker)),
        options_(std::move(options)),
        sink_(std::move(sink)) {}

  ~WinRecognitionSession() override {
    Cancel();
  }

  SpeechResult<void> StartOnWorker() {
    try {
      WinSpeechRecognizer recognizer{nullptr};
      if (options_.locale && !options_.locale->empty()) {
        Language lang(winrt::to_hstring(*options_.locale));
        recognizer = WinSpeechRecognizer(lang);
      } else {
        recognizer = WinSpeechRecognizer();
      }

      if (options_.offline == OfflinePolicy::RequireOnDevice) {
        const auto grammar_langs = WinSpeechRecognizer::SupportedGrammarLanguages();
        const std::string target = winrt::to_string(recognizer.CurrentLanguage().LanguageTag());
        bool installed = false;
        for (const auto& lang : grammar_langs) {
          if (LocaleMatchesFilter(winrt::to_string(lang.LanguageTag()), target)) {
            installed = true;
            break;
          }
        }
        if (!installed) {
          return SpeechResult<void>::Failure(SpeechError{
              SpeechErrorCode::NetworkRequired,
              "No installed offline Windows speech pack was found for the selected locale"});
        }
      }

      if (options_.silence_timeout) {
        const auto timeout = TimeSpan(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          *options_.silence_timeout)
                                          .count() /
                                      100);
        recognizer.Timeouts().EndSilenceTimeout(timeout);
        recognizer.Timeouts().BabbleTimeout(timeout);
      }

      const auto compilation = recognizer.CompileConstraintsAsync().get();
      if (compilation.Status() != wsr::SpeechRecognitionResultStatus::Success) {
        return SpeechResult<void>::Failure(MapRecognitionResultStatus(compilation.Status()));
      }

      auto session = recognizer.ContinuousRecognitionSession();
      std::weak_ptr<WinRecognitionSession> weak = weak_from_this();

      if (options_.interim_results) {
        hyp_token_ = recognizer.HypothesisGenerated(
            [weak](const WinSpeechRecognizer&, const wsr::SpeechRecognitionHypothesisGeneratedEventArgs& args) {
              const auto self = weak.lock();
              if (!self) {
                return;
              }
              RecognitionResult res;
              {
                std::scoped_lock lock(self->mutex_);
                if (self->ended_) {
                  return;
                }
                res.segment_id = self->segment_id_;
              }
              res.is_final = false;
              res.text = winrt::to_string(args.Hypothesis().Text());
              self->sink_->OnResult(std::move(res));
            });
      }

      result_token_ = session.ResultGenerated(
          [weak](const wsr::SpeechContinuousRecognitionSession&,
                 const wsr::SpeechContinuousRecognitionResultGeneratedEventArgs& args) {
            const auto self = weak.lock();
            if (!self) {
              return;
            }
            const auto sr = args.Result();
            if (!sr) {
              return;
            }
            RecognitionResult res;
            bool stop_after_single = false;
            {
              std::scoped_lock lock(self->mutex_);
              if (self->ended_) {
                return;
              }
              res.segment_id = self->segment_id_++;
              stop_after_single = !self->options_.continuous;
            }
            res.is_final = true;
            res.text = winrt::to_string(sr.Text());
            res.confidence = static_cast<float>(sr.RawConfidence());

            if (self->options_.max_alternatives > 1) {
              try {
                const auto alts = sr.GetAlternates(self->options_.max_alternatives);
                for (std::uint32_t i = 1; i < alts.Size(); ++i) {
                  const auto alt = alts.GetAt(i);
                  res.alternatives.push_back(RecognitionAlternative{
                      winrt::to_string(alt.Text()),
                      static_cast<float>(alt.RawConfidence())});
                }
              } catch (...) {
              }
            }

            if (!res.text.empty()) {
              self->sink_->OnResult(std::move(res));
            }
            if (stop_after_single) {
              self->worker_->Post([weak] {
                if (const auto locked = weak.lock()) {
                  locked->StopInternalOnWorker(RecognitionEndReason::Completed);
                }
              });
            }
          });

      completed_token_ = session.Completed(
          [weak](const wsr::SpeechContinuousRecognitionSession&,
                 const wsr::SpeechContinuousRecognitionCompletedEventArgs& args) {
            const auto self = weak.lock();
            if (!self) {
              return;
            }
            const auto status = args.Status();
            RecognitionEndReason reason = RecognitionEndReason::Completed;
            std::optional<SpeechError> err;
            {
              std::scoped_lock lock(self->mutex_);
              if (self->ended_) {
                return;
              }
              if (self->finishing_) {
                reason = RecognitionEndReason::StoppedByCaller;
              } else if (status != wsr::SpeechRecognitionResultStatus::Success) {
                reason = (status == wsr::SpeechRecognitionResultStatus::UserCanceled)
                    ? RecognitionEndReason::Cancelled
                    : RecognitionEndReason::Failed;
                if (reason == RecognitionEndReason::Failed) {
                  err = MapRecognitionResultStatus(status);
                }
              }
            }
            self->FinalizeOnWorker(reason, std::move(err));
          });

      {
        std::scoped_lock lock(mutex_);
        recognizer_ = recognizer;
      }

      session.StartAsync().get();
      sink_->OnStateChanged(RecognitionState::Listening);
      return SpeechResult<void>::Success();
    } catch (const winrt::hresult_error& error) {
      CleanupRecognizerOnWorker();
      return SpeechResult<void>::Failure(MapWinRtError(error, "Failed to start Windows speech recognition"));
    } catch (const std::exception& error) {
      CleanupRecognizerOnWorker();
      return SpeechResult<void>::Failure(SpeechError{SpeechErrorCode::Failed, error.what()});
    }
  }

  void Finish(CallbackCompletion<SpeechResult<void>> completion) override {
    auto self = shared_from_this();
    worker_->Post([self = std::move(self), completion] {
      {
        std::scoped_lock lock(self->mutex_);
        if (self->ended_) {
          completion.Complete(SpeechResult<void>::Success());
          return;
        }
        self->finishing_ = true;
      }
      self->StopInternalOnWorker(RecognitionEndReason::StoppedByCaller);
      completion.Complete(SpeechResult<void>::Success());
    });
  }

  void Cancel() noexcept override {
    auto self = weak_from_this();
    {
      std::scoped_lock lock(mutex_);
      if (ended_) {
        return;
      }
      ended_ = true;
    }
    if (worker_) {
      worker_->Post([self = std::move(self)] {
        if (const auto locked = self.lock()) {
          locked->AbortRecognizerOnWorker();
        }
      });
    }
  }

private:
  void StopInternalOnWorker(RecognitionEndReason reason) {
    WinSpeechRecognizer rec{nullptr};
    {
      std::scoped_lock lock(mutex_);
      if (ended_) {
        return;
      }
      rec = recognizer_;
    }
    if (rec) {
      try {
        rec.ContinuousRecognitionSession().StopAsync().get();
      } catch (...) {
      }
    }
    FinalizeOnWorker(reason, std::nullopt);
  }

  void AbortRecognizerOnWorker() {
    WinSpeechRecognizer rec{nullptr};
    {
      std::scoped_lock lock(mutex_);
      rec = std::exchange(recognizer_, nullptr);
    }
    if (rec) {
      try {
        if (hyp_token_.value) {
          rec.HypothesisGenerated(hyp_token_);
          hyp_token_ = {};
        }
        auto session = rec.ContinuousRecognitionSession();
        if (result_token_.value) {
          session.ResultGenerated(result_token_);
          result_token_ = {};
        }
        if (completed_token_.value) {
          session.Completed(completed_token_);
          completed_token_ = {};
        }
        session.CancelAsync().get();
      } catch (...) {
      }
      try {
        rec.Close();
      } catch (...) {
      }
    }
  }

  void CleanupRecognizerOnWorker() {
    WinSpeechRecognizer rec{nullptr};
    {
      std::scoped_lock lock(mutex_);
      rec = std::exchange(recognizer_, nullptr);
    }
    if (rec) {
      try {
        if (hyp_token_.value) {
          rec.HypothesisGenerated(hyp_token_);
          hyp_token_ = {};
        }
        auto session = rec.ContinuousRecognitionSession();
        if (result_token_.value) {
          session.ResultGenerated(result_token_);
          result_token_ = {};
        }
        if (completed_token_.value) {
          session.Completed(completed_token_);
          completed_token_ = {};
        }
        rec.Close();
      } catch (...) {
      }
    }
  }

  void FinalizeOnWorker(RecognitionEndReason reason, std::optional<SpeechError> error) {
    {
      std::scoped_lock lock(mutex_);
      if (ended_) {
        return;
      }
      ended_ = true;
    }
    CleanupRecognizerOnWorker();
    sink_->OnEnded(RecognitionEnded{reason, std::move(error)});
  }

  std::shared_ptr<WinRtWorker> worker_;
  RecognitionOptions options_;
  std::shared_ptr<PlatformRecognitionSink> sink_;
  std::mutex mutex_;
  WinSpeechRecognizer recognizer_{nullptr};
  winrt::event_token hyp_token_{};
  winrt::event_token result_token_{};
  winrt::event_token completed_token_{};
  std::uint64_t segment_id_ = 1;
  bool finishing_ = false;
  bool ended_ = false;
};

struct WinActivePlayback {
  UtteranceId id;
  std::string text;
  std::shared_ptr<PlatformUtteranceSink> sink;
  MediaPlayer player{nullptr};
  MediaPlaybackItem item{nullptr};
  MediaSource source{nullptr};
  winrt::event_token opened_token{};
  winrt::event_token ended_token{};
  winrt::event_token failed_token{};
  winrt::event_token tracks_token{};
  std::vector<std::pair<TimedMetadataTrack, winrt::event_token>> cue_tokens;
  bool started_emitted = false;
  bool finished = false;
};

class WinSpeechBackend final
    : public PlatformSpeechBackend,
      public std::enable_shared_from_this<WinSpeechBackend> {
public:
  WinSpeechBackend() : worker_(std::make_shared<WinRtWorker>()) {}

  ~WinSpeechBackend() override {
    Shutdown();
  }

  void QueryRecognitionCapabilities(
      CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion) override {
    worker_->Post([completion] {
      try {
        RecognitionCapabilities caps;
        const auto topic_langs = WinSpeechRecognizer::SupportedTopicLanguages();
        const auto grammar_langs = WinSpeechRecognizer::SupportedGrammarLanguages();

        std::vector<std::string> offline_tags;
        offline_tags.reserve(grammar_langs.Size());
        for (const auto& lang : grammar_langs) {
          offline_tags.push_back(NormalizeLocaleTag(winrt::to_string(lang.LanguageTag())));
        }

        caps.available = topic_langs.Size() > 0 || grammar_langs.Size() > 0;
        caps.supports_streaming_interim = caps.available;
        caps.supports_continuous = caps.available;
        caps.supports_audio_level = false;
        caps.supports_auto_punctuation = false;
        caps.supports_contextual_phrases = false;

        try {
          if (const auto sys = WinSpeechRecognizer::SystemSpeechLanguage()) {
            caps.default_locale = winrt::to_string(sys.LanguageTag());
          }
        } catch (...) {
        }

        caps.locales.reserve(topic_langs.Size());
        for (const auto& lang : topic_langs) {
          const std::string tag = winrt::to_string(lang.LanguageTag());
          const std::string norm = NormalizeLocaleTag(tag);
          const bool on_device =
              std::find(offline_tags.begin(), offline_tags.end(), norm) != offline_tags.end();
          if (on_device) {
            caps.supports_on_device = true;
          }
          caps.locales.push_back(LocaleInfo{
              tag,
              winrt::to_string(lang.DisplayName()),
              on_device,
          });
        }
        std::sort(caps.locales.begin(), caps.locales.end(), [](const LocaleInfo& a, const LocaleInfo& b) {
          return a.id < b.id;
        });
        completion.Complete(SpeechResult<RecognitionCapabilities>::Success(std::move(caps)));
      } catch (const winrt::hresult_error& error) {
        completion.Complete(SpeechResult<RecognitionCapabilities>::Failure(
            MapWinRtError(error, "Failed to query Windows speech recognition capabilities")));
      } catch (const std::exception& error) {
        completion.Complete(SpeechResult<RecognitionCapabilities>::Failure(
            SpeechError{SpeechErrorCode::Failed, error.what()}));
      }
    });
  }

  void QueryLocale(
      std::string locale, CallbackCompletion<SpeechResult<LocaleInfo>> completion) override {
    worker_->Post([locale = std::move(locale), completion] {
      try {
        const auto topic_langs = WinSpeechRecognizer::SupportedTopicLanguages();
        const auto grammar_langs = WinSpeechRecognizer::SupportedGrammarLanguages();

        auto matches = [&](const Language& lang) {
          return LocaleMatchesFilter(winrt::to_string(lang.LanguageTag()), locale);
        };

        bool on_device = false;
        for (const auto& lang : grammar_langs) {
          if (matches(lang)) {
            on_device = true;
            break;
          }
        }
        for (const auto& lang : topic_langs) {
          if (matches(lang)) {
            completion.Complete(SpeechResult<LocaleInfo>::Success(LocaleInfo{
                winrt::to_string(lang.LanguageTag()),
                winrt::to_string(lang.DisplayName()),
                on_device,
            }));
            return;
          }
        }
        completion.Complete(SpeechResult<LocaleInfo>::Failure(SpeechError{
            SpeechErrorCode::Unavailable, "Locale is not supported by Windows SpeechRecognizer"}));
      } catch (const winrt::hresult_error& error) {
        completion.Complete(SpeechResult<LocaleInfo>::Failure(
            MapWinRtError(error, "Failed to query Windows recognition locale")));
      }
    });
  }

  void CheckRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    // Desktop Win32 apps do not expose a non-prompting WinRT speech privacy query API;
    // microphone privacy is enforced by Windows when recognition starts.
    completion.Complete(SpeechResult<RecognitionAccess>::Success(
        RecognitionAccess{SpeechAccess::NotRequired, SpeechAccess::Unknown}));
  }

  void RequestRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    completion.Complete(SpeechResult<RecognitionAccess>::Success(
        RecognitionAccess{SpeechAccess::NotRequired, SpeechAccess::Unknown}));
  }

  void StartRecognition(
      RecognitionOptions options,
      std::shared_ptr<PlatformRecognitionSink> sink,
      CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) override {
    auto session = std::make_shared<WinRecognitionSession>(worker_, std::move(options), std::move(sink));
    worker_->Post([session = std::move(session), completion]() mutable {
      auto started = session->StartOnWorker();
      if (!started.Succeeded()) {
        completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
            std::move(started).Error()));
        return;
      }
      completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Success(
          std::move(session)));
    });
  }

  void QuerySynthesisCapabilities(
      CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion) override {
    worker_->Post([completion] {
      try {
        SynthesisCapabilities caps;
        const auto voices = WinSpeechSynthesizer::AllVoices();
        caps.available = voices.Size() > 0;
        caps.supports_pause = caps.available;
        caps.supports_word_progress = caps.available;
        caps.supports_pitch = caps.available;
        caps.supports_rate = caps.available;
        if (caps.available) {
          if (const auto def = WinSpeechSynthesizer::DefaultVoice()) {
            caps.default_voice_id = winrt::to_string(def.Id());
          }
        }
        completion.Complete(SpeechResult<SynthesisCapabilities>::Success(std::move(caps)));
      } catch (const winrt::hresult_error& error) {
        completion.Complete(SpeechResult<SynthesisCapabilities>::Failure(
            MapWinRtError(error, "Failed to query Windows synthesis capabilities")));
      } catch (const std::exception& error) {
        completion.Complete(SpeechResult<SynthesisCapabilities>::Failure(
            SpeechError{SpeechErrorCode::Failed, error.what()}));
      }
    });
  }

  void ListVoices(
      std::optional<std::string> locale_filter,
      CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) override {
    worker_->Post([filter = std::move(locale_filter), completion] {
      try {
        const auto voices = WinSpeechSynthesizer::AllVoices();
        std::string default_id;
        if (const auto def = WinSpeechSynthesizer::DefaultVoice()) {
          default_id = winrt::to_string(def.Id());
        }

        std::vector<VoiceInfo> out;
        out.reserve(voices.Size());
        for (const auto& v : voices) {
          const std::string loc = winrt::to_string(v.Language());
          if (filter && !filter->empty() && !LocaleMatchesFilter(loc, *filter)) {
            continue;
          }
          VoiceInfo info;
          info.id = winrt::to_string(v.Id());
          info.name = winrt::to_string(v.DisplayName());
          info.locale = loc;
          info.quality = VoiceQuality::Default;
          info.gender = (v.Gender() == wss::VoiceGender::Female)
              ? VoiceGender::Female
              : VoiceGender::Male;
          info.is_default = (!default_id.empty() && info.id == default_id);
          info.requires_network = false;
          out.push_back(std::move(info));
        }
        completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(out)));
      } catch (const winrt::hresult_error& error) {
        completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Failure(
            MapWinRtError(error, "Failed to list Windows voices")));
      } catch (const std::exception& error) {
        completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Failure(
            SpeechError{SpeechErrorCode::Failed, error.what()}));
      }
    });
  }

  void StartUtterance(
      UtteranceId id,
      UtteranceRequest request,
      std::shared_ptr<PlatformUtteranceSink> sink,
      std::function<void(SpeechResult<void>)> on_started) override {
    auto self = shared_from_this();
    worker_->Post([self = std::move(self),
                   id,
                   request = std::move(request),
                   sink = std::move(sink),
                   on_started = std::move(on_started)]() mutable {
      self->StartUtteranceOnWorker(id, std::move(request), std::move(sink), std::move(on_started));
    });
  }

  void PauseSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    auto self = shared_from_this();
    worker_->Post([self = std::move(self), completion] {
      std::shared_ptr<WinActivePlayback> playback;
      {
        std::scoped_lock lock(self->playback_mutex_);
        playback = self->active_playback_;
      }
      if (playback && playback->player && !playback->finished) {
        try {
          playback->player.Pause();
          playback->sink->OnPause(playback->id);
        } catch (const winrt::hresult_error& error) {
          completion.Complete(SpeechResult<void>::Failure(
              MapWinRtError(error, "Failed to pause Windows speech playback")));
          return;
        }
      }
      completion.Complete(SpeechResult<void>::Success());
    });
  }

  void ResumeSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    auto self = shared_from_this();
    worker_->Post([self = std::move(self), completion] {
      std::shared_ptr<WinActivePlayback> playback;
      {
        std::scoped_lock lock(self->playback_mutex_);
        playback = self->active_playback_;
      }
      if (playback && playback->player && !playback->finished) {
        try {
          playback->player.Play();
          playback->sink->OnResume(playback->id);
        } catch (const winrt::hresult_error& error) {
          completion.Complete(SpeechResult<void>::Failure(
              MapWinRtError(error, "Failed to resume Windows speech playback")));
          return;
        }
      }
      completion.Complete(SpeechResult<void>::Success());
    });
  }

  void StopActiveUtterance() noexcept override {
    std::shared_ptr<WinActivePlayback> playback;
    {
      std::scoped_lock lock(playback_mutex_);
      playback = std::exchange(active_playback_, nullptr);
    }
    if (playback && worker_) {
      worker_->Post([playback = std::move(playback)] {
        CleanupPlayback(playback);
      });
    }
  }

  void Shutdown() noexcept override {
    StopActiveUtterance();
    if (worker_) {
      worker_->Stop();
    }
  }

private:
  static void CleanupPlayback(const std::shared_ptr<WinActivePlayback>& playback) noexcept {
    if (!playback) {
      return;
    }
    playback->finished = true;
    try {
      for (auto& [track, token] : playback->cue_tokens) {
        if (token.value) {
          track.CueEntered(token);
        }
      }
      playback->cue_tokens.clear();
      if (playback->item && playback->tracks_token.value) {
        playback->item.TimedMetadataTracksChanged(playback->tracks_token);
        playback->tracks_token = {};
      }
      if (playback->player) {
        if (playback->opened_token.value) {
          playback->player.MediaOpened(playback->opened_token);
          playback->opened_token = {};
        }
        if (playback->ended_token.value) {
          playback->player.MediaEnded(playback->ended_token);
          playback->ended_token = {};
        }
        if (playback->failed_token.value) {
          playback->player.MediaFailed(playback->failed_token);
          playback->failed_token = {};
        }
        playback->player.Pause();
        playback->player.Source(nullptr);
        playback->player.Close();
        playback->player = nullptr;
      }
      if (playback->source) {
        playback->source.Close();
        playback->source = nullptr;
      }
      playback->item = nullptr;
    } catch (...) {
    }
  }

  void AttachWordBoundaryTracks(const std::shared_ptr<WinActivePlayback>& playback) {
    if (!playback || !playback->item) {
      return;
    }
    const auto tracks = playback->item.TimedMetadataTracks();
    for (std::uint32_t i = 0; i < tracks.Size(); ++i) {
      const auto track = tracks.GetAt(i);
      if (track.TimedMetadataKind() == TimedMetadataKind::Speech) {
        tracks.SetPresentationMode(i, TimedMetadataTrackPresentationMode::ApplicationPresented);
        std::weak_ptr<WinActivePlayback> weak_pb = playback;
        auto token = track.CueEntered(
            [weak_pb](const TimedMetadataTrack&, const MediaCueEventArgs& args) {
              const auto pb = weak_pb.lock();
              if (!pb || pb->finished) {
                return;
              }
              const auto speech_cue = args.Cue().try_as<SpeechCue>();
              if (!speech_cue) {
                return;
              }
              const auto start_opt = speech_cue.StartPositionInInput();
              if (!start_opt) {
                return;
              }
              const std::size_t utf16_start = static_cast<std::size_t>(start_opt.Value());
              std::size_t utf16_len = 0;
              if (const auto end_opt = speech_cue.EndPositionInInput()) {
                const auto end_val = static_cast<std::size_t>(end_opt.Value());
                if (end_val >= utf16_start) {
                  utf16_len = end_val - utf16_start + 1;
                }
              }
              const auto [utf8_off, utf8_len] = Utf16RangeToUtf8(pb->text, utf16_start, utf16_len);
              const auto elapsed_ms = std::chrono::milliseconds(
                  speech_cue.StartTime().count() / 10000);
              pb->sink->OnProgress(SpeechProgress{pb->id, utf8_off, utf8_len, elapsed_ms});
            });
        playback->cue_tokens.emplace_back(track, token);
      }
    }
  }

  void StartUtteranceOnWorker(
      UtteranceId id,
      UtteranceRequest request,
      std::shared_ptr<PlatformUtteranceSink> sink,
      std::function<void(SpeechResult<void>)> on_started) {
    try {
      WinSpeechSynthesizer synth;
      const auto all_voices = WinSpeechSynthesizer::AllVoices();

      if (request.voice_id) {
        wss::VoiceInformation matched{nullptr};
        for (const auto& v : all_voices) {
          if (winrt::to_string(v.Id()) == *request.voice_id) {
            matched = v;
            break;
          }
        }
        if (!matched) {
          on_started(SpeechResult<void>::Failure(
              SpeechError{SpeechErrorCode::InvalidArgument, "Requested voice_id was not found"}));
          return;
        }
        synth.Voice(matched);
      } else if (request.locale) {
        for (const auto& v : all_voices) {
          if (LocaleMatchesFilter(winrt::to_string(v.Language()), *request.locale)) {
            synth.Voice(v);
            break;
          }
        }
      }

      const auto opts = synth.Options();
      // WinRT SpeakingRate accepts [0.5, 6.0], AudioPitch [0.0, 2.0], AudioVolume [0.0, 1.0].
      opts.SpeakingRate(std::clamp(static_cast<double>(request.rate), 0.5, 6.0));
      opts.AudioPitch(std::clamp(static_cast<double>(request.pitch), 0.0, 2.0));
      opts.AudioVolume(std::clamp(static_cast<double>(request.volume), 0.0, 1.0));
      opts.IncludeWordBoundaryMetadata(true);

      const auto stream = synth.SynthesizeTextToStreamAsync(winrt::to_hstring(request.text)).get();
      synth.Close();

      auto playback = std::make_shared<WinActivePlayback>();
      playback->id = id;
      playback->text = std::move(request.text);
      playback->sink = std::move(sink);
      playback->source = MediaSource::CreateFromStream(stream, stream.ContentType());
      playback->item = MediaPlaybackItem(playback->source);
      playback->player = MediaPlayer();
      playback->player.AutoPlay(false);

      AttachWordBoundaryTracks(playback);

      std::weak_ptr<WinSpeechBackend> weak_backend = weak_from_this();
      std::weak_ptr<WinActivePlayback> weak_pb = playback;

      playback->tracks_token = playback->item.TimedMetadataTracksChanged(
          [weak_backend, weak_pb](
              const MediaPlaybackItem&,
              const winrt::Windows::Foundation::Collections::IVectorChangedEventArgs&) {
            const auto backend = weak_backend.lock();
            const auto pb = weak_pb.lock();
            if (backend && pb && !pb->finished) {
              backend->worker_->Post([backend, weak_pb] {
                if (const auto locked = weak_pb.lock(); locked && !locked->finished) {
                  backend->AttachWordBoundaryTracks(locked);
                }
              });
            }
          });

      playback->opened_token = playback->player.MediaOpened(
          [weak_pb](const MediaPlayer& player, const IInspectable&) {
            const auto pb = weak_pb.lock();
            if (!pb || pb->finished) {
              return;
            }
            if (!pb->started_emitted) {
              pb->started_emitted = true;
              pb->sink->OnStart(pb->id);
            }
            player.Play();
          });

      playback->ended_token = playback->player.MediaEnded(
          [weak_backend, weak_pb](const MediaPlayer&, const IInspectable&) {
            const auto backend = weak_backend.lock();
            const auto pb = weak_pb.lock();
            if (!backend || !pb) {
              return;
            }
            backend->FinishPlayback(pb, UtteranceEndReason::Completed, std::nullopt);
          });

      playback->failed_token = playback->player.MediaFailed(
          [weak_backend, weak_pb](const MediaPlayer&, const MediaPlayerFailedEventArgs& args) {
            const auto backend = weak_backend.lock();
            const auto pb = weak_pb.lock();
            if (!backend || !pb) {
              return;
            }
            SpeechError err{
                SpeechErrorCode::Failed,
                winrt::to_string(args.ErrorMessage()),
                FormatHResult(static_cast<HRESULT>(args.ExtendedErrorCode().value))};
            backend->FinishPlayback(pb, UtteranceEndReason::Failed, std::move(err));
          });

      {
        std::scoped_lock lock(playback_mutex_);
        if (active_playback_) {
          CleanupPlayback(active_playback_);
        }
        active_playback_ = playback;
      }

      playback->player.Source(playback->item);
      on_started(SpeechResult<void>::Success());
    } catch (const winrt::hresult_error& error) {
      on_started(SpeechResult<void>::Failure(
          MapWinRtError(error, "Failed to synthesize speech on Windows")));
    } catch (const std::exception& error) {
      on_started(SpeechResult<void>::Failure(SpeechError{SpeechErrorCode::Failed, error.what()}));
    }
  }

  void FinishPlayback(
      const std::shared_ptr<WinActivePlayback>& playback,
      UtteranceEndReason reason,
      std::optional<SpeechError> error) {
    bool owned = false;
    {
      std::scoped_lock lock(playback_mutex_);
      if (active_playback_ == playback) {
        active_playback_.reset();
        owned = true;
      }
    }
    if (!owned || playback->finished) {
      return;
    }
    const auto id = playback->id;
    const auto sink = playback->sink;
    worker_->Post([playback] {
      CleanupPlayback(playback);
    });
    sink->OnFinish(UtteranceOutcome{id, reason, std::move(error)});
  }

  std::shared_ptr<WinRtWorker> worker_;
  std::mutex playback_mutex_;
  std::shared_ptr<WinActivePlayback> active_playback_;
};

} // namespace

std::shared_ptr<PlatformSpeechBackend> CreatePlatformSpeechBackend(Runtime&) {
  return std::make_shared<WinSpeechBackend>();
}

} // namespace huxerui::speech::detail
