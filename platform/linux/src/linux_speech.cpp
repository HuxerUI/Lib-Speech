#include <dlfcn.h>

#include "platform_speech.h"
#include "speech_utf.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace huxerui::speech::detail {
namespace {

// Minimal ABI-compatible subset of <speech-dispatcher/libspeechd.h> so builds succeed
// on Linux hosts without libspeechd-dev installed.
extern "C" {

enum SpdConnectionMode {
  SPD_MODE_SINGLE = 0,
  SPD_MODE_THREADED = 1,
};

enum SpdPriority {
  SPD_IMPORTANT = 1,
  SPD_MESSAGE = 2,
  SPD_TEXT = 3,
  SPD_NOTIFICATION = 4,
  SPD_PROGRESS = 5,
};

enum SpdNotification {
  SPD_BEGIN = 1,
  SPD_END = 2,
  SPD_INDEX_MARKS = 4,
  SPD_CANCEL = 8,
  SPD_PAUSE = 16,
  SPD_RESUME = 32,
  SPD_ALL = 0x3F,
};

enum SpdNotificationType {
  SPD_EVENT_BEGIN = 0,
  SPD_EVENT_END = 1,
  SPD_EVENT_INDEX_MARK = 2,
  SPD_EVENT_CANCEL = 3,
  SPD_EVENT_PAUSE = 4,
  SPD_EVENT_RESUME = 5,
};

using SpdCallbackFn = void (*)(std::size_t msg_id, std::size_t client_id, SpdNotificationType state);
using SpdCallbackImFn = void (*)(
    std::size_t msg_id, std::size_t client_id, SpdNotificationType state, char* index_mark);

struct SpdVoice {
  char* name;
  char* language;
  char* variant;
};

// Matches the leading public callback fields of SPDConnection in libspeechd 0.8–0.12+.
struct SpdConnection {
  SpdCallbackFn callback_begin;
  SpdCallbackFn callback_end;
  SpdCallbackFn callback_cancel;
  SpdCallbackFn callback_pause;
  SpdCallbackFn callback_resume;
  SpdCallbackImFn callback_im;
};

} // extern "C"

struct SpeechdApi {
  using OpenFn = SpdConnection* (*)(const char*, const char*, const char*, SpdConnectionMode);
  using CloseFn = void (*)(SpdConnection*);
  using SayFn = int (*)(SpdConnection*, SpdPriority, const char*);
  using SimpleFn = int (*)(SpdConnection*);
  using SetIntFn = int (*)(SpdConnection*, signed int);
  using SetStrFn = int (*)(SpdConnection*, const char*);
  using SetNotifFn = int (*)(SpdConnection*, SpdNotification);
  using ListVoicesFn = SpdVoice** (*)(SpdConnection*);
  using FreeVoicesFn = void (*)(SpdVoice**);

  void* handle = nullptr;
  OpenFn spd_open = nullptr;
  CloseFn spd_close = nullptr;
  SayFn spd_say = nullptr;
  SimpleFn spd_stop = nullptr;
  SimpleFn spd_cancel = nullptr;
  SimpleFn spd_pause = nullptr;
  SimpleFn spd_resume = nullptr;
  SetIntFn spd_set_voice_rate = nullptr;
  SetIntFn spd_set_voice_pitch = nullptr;
  SetIntFn spd_set_volume = nullptr;
  SetStrFn spd_set_language = nullptr;
  SetStrFn spd_set_synthesis_voice = nullptr;
  SetNotifFn spd_set_notification_on = nullptr;
  ListVoicesFn spd_list_synthesis_voices = nullptr;
  FreeVoicesFn free_spd_voices = nullptr;

  SpeechdApi() {
    handle = dlopen("libspeechd.so.2", RTLD_LOCAL | RTLD_NOW);
    if (!handle) {
      handle = dlopen("libspeechd.so", RTLD_LOCAL | RTLD_NOW);
    }
    if (!handle) {
      return;
    }
    spd_open = reinterpret_cast<OpenFn>(dlsym(handle, "spd_open"));
    spd_close = reinterpret_cast<CloseFn>(dlsym(handle, "spd_close"));
    spd_say = reinterpret_cast<SayFn>(dlsym(handle, "spd_say"));
    spd_stop = reinterpret_cast<SimpleFn>(dlsym(handle, "spd_stop"));
    spd_cancel = reinterpret_cast<SimpleFn>(dlsym(handle, "spd_cancel"));
    spd_pause = reinterpret_cast<SimpleFn>(dlsym(handle, "spd_pause"));
    spd_resume = reinterpret_cast<SimpleFn>(dlsym(handle, "spd_resume"));
    spd_set_voice_rate = reinterpret_cast<SetIntFn>(dlsym(handle, "spd_set_voice_rate"));
    spd_set_voice_pitch = reinterpret_cast<SetIntFn>(dlsym(handle, "spd_set_voice_pitch"));
    spd_set_volume = reinterpret_cast<SetIntFn>(dlsym(handle, "spd_set_volume"));
    spd_set_language = reinterpret_cast<SetStrFn>(dlsym(handle, "spd_set_language"));
    spd_set_synthesis_voice = reinterpret_cast<SetStrFn>(dlsym(handle, "spd_set_synthesis_voice"));
    spd_set_notification_on = reinterpret_cast<SetNotifFn>(dlsym(handle, "spd_set_notification_on"));
    spd_list_synthesis_voices = reinterpret_cast<ListVoicesFn>(dlsym(handle, "spd_list_synthesis_voices"));
    free_spd_voices = reinterpret_cast<FreeVoicesFn>(dlsym(handle, "free_spd_voices"));
  }

  ~SpeechdApi() {
    if (handle) {
      dlclose(handle);
    }
  }

  bool Loaded() const noexcept {
    return handle && spd_open && spd_close && spd_say && spd_stop && spd_cancel;
  }
};

const SpeechdApi& Speechd() {
  static const SpeechdApi api;
  return api;
}

int MapRateToSpeechd(float rate) noexcept {
  const float clamped = std::clamp(rate, kMinRate, kMaxRate);
  if (clamped <= 1.0F) {
    return static_cast<int>(std::lround(((clamped - kMinRate) / (1.0F - kMinRate) - 1.0F) * 100.0F));
  }
  return static_cast<int>(std::lround(((clamped - 1.0F) / (kMaxRate - 1.0F)) * 100.0F));
}

int MapPitchToSpeechd(float pitch) noexcept {
  const float clamped = std::clamp(pitch, kMinPitch, kMaxPitch);
  if (clamped <= 1.0F) {
    return static_cast<int>(std::lround(((clamped - kMinPitch) / (1.0F - kMinPitch) - 1.0F) * 100.0F));
  }
  return static_cast<int>(std::lround(((clamped - 1.0F) / (kMaxPitch - 1.0F)) * 100.0F));
}

int MapVolumeToSpeechd(float volume) noexcept {
  const float clamped = std::clamp(volume, kMinVolume, kMaxVolume);
  return static_cast<int>(std::lround(clamped * 200.0F - 100.0F));
}

class LinuxSpeechBackend;

// speech-dispatcher C callbacks do not carry a user_data pointer, so route by active backend instance.
std::mutex g_speechd_registry_mutex;
std::weak_ptr<LinuxSpeechBackend> g_active_speechd_backend;

class LinuxSpeechBackend final
    : public PlatformSpeechBackend,
      public std::enable_shared_from_this<LinuxSpeechBackend> {
public:
  LinuxSpeechBackend() : worker_([this] { WorkerLoop(); }) {}

  ~LinuxSpeechBackend() override {
    Shutdown();
  }

  void QueryRecognitionCapabilities(
      CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion) override {
    completion.Complete(SpeechResult<RecognitionCapabilities>::Success(RecognitionCapabilities{}));
  }

  void QueryLocale(
      std::string, CallbackCompletion<SpeechResult<LocaleInfo>> completion) override {
    completion.Complete(SpeechResult<LocaleInfo>::Failure(SpeechError{
        SpeechErrorCode::Unsupported,
        "Native speech recognition is not available on Linux"}));
  }

  void CheckRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    completion.Complete(SpeechResult<RecognitionAccess>::Success(
        RecognitionAccess{SpeechAccess::NotRequired, SpeechAccess::Unknown}));
  }

  void RequestRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    completion.Complete(SpeechResult<RecognitionAccess>::Failure(SpeechError{
        SpeechErrorCode::Unsupported,
        "Native speech recognition is not available on Linux"}));
  }

  void StartRecognition(
      RecognitionOptions,
      std::shared_ptr<PlatformRecognitionSink>,
      CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) override {
    completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(SpeechError{
        SpeechErrorCode::Unsupported,
        "Native speech recognition is not available on Linux"}));
  }

  void QuerySynthesisCapabilities(
      CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion) override {
    PostWorker([self = shared_from_this(), completion] {
      SynthesisCapabilities caps;
      if (self->EnsureConnectedOnWorker()) {
        const auto& api = Speechd();
        caps.available = true;
        caps.supports_pause = (api.spd_pause != nullptr && api.spd_resume != nullptr);
        caps.supports_word_progress = false;
        caps.supports_pitch = (api.spd_set_voice_pitch != nullptr);
        caps.supports_rate = (api.spd_set_voice_rate != nullptr);
      }
      completion.Complete(SpeechResult<SynthesisCapabilities>::Success(std::move(caps)));
    });
  }

  void ListVoices(
      std::optional<std::string> locale_filter,
      CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) override {
    PostWorker([self = shared_from_this(), filter = std::move(locale_filter), completion] {
      std::vector<VoiceInfo> out;
      if (!self->EnsureConnectedOnWorker()) {
        completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(out)));
        return;
      }
      const auto& api = Speechd();
      if (!api.spd_list_synthesis_voices) {
        completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(out)));
        return;
      }
      SpdVoice** voices = api.spd_list_synthesis_voices(self->connection_);
      if (!voices) {
        completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(out)));
        return;
      }
      for (std::size_t i = 0; voices[i] != nullptr; ++i) {
        const std::string name = voices[i]->name ? voices[i]->name : "";
        const std::string lang = voices[i]->language ? voices[i]->language : "";
        if (filter && !filter->empty() && !LocaleMatchesFilter(lang, *filter)) {
          continue;
        }
        VoiceInfo info;
        info.id = name;
        info.name = name;
        info.locale = lang;
        info.quality = VoiceQuality::Default;
        info.gender = VoiceGender::Unspecified;
        info.is_default = (i == 0);
        info.requires_network = false;
        out.push_back(std::move(info));
      }
      if (api.free_spd_voices) {
        api.free_spd_voices(voices);
      }
      completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(out)));
    });
  }

  void StartUtterance(
      UtteranceId id,
      UtteranceRequest request,
      std::shared_ptr<PlatformUtteranceSink> sink,
      std::function<void(SpeechResult<void>)> on_started) override {
    PostWorker([self = shared_from_this(),
                id,
                request = std::move(request),
                sink = std::move(sink),
                on_started = std::move(on_started)]() mutable {
      if (!self->EnsureConnectedOnWorker()) {
        on_started(SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Unavailable,
            "Linux speech-dispatcher (libspeechd.so.2) is not available or daemon is not running"}));
        return;
      }
      const auto& api = Speechd();
      if (api.spd_set_voice_rate) {
        api.spd_set_voice_rate(self->connection_, MapRateToSpeechd(request.rate));
      }
      if (api.spd_set_voice_pitch) {
        api.spd_set_voice_pitch(self->connection_, MapPitchToSpeechd(request.pitch));
      }
      if (api.spd_set_volume) {
        api.spd_set_volume(self->connection_, MapVolumeToSpeechd(request.volume));
      }
      if (request.voice_id && api.spd_set_synthesis_voice) {
        api.spd_set_synthesis_voice(self->connection_, request.voice_id->c_str());
      } else if (request.locale && api.spd_set_language) {
        api.spd_set_language(self->connection_, request.locale->c_str());
      }

      {
        std::scoped_lock lock(self->active_mutex_);
        self->active_id_ = id;
        self->active_sink_ = sink;
        self->active_msg_id_ = 0;
      }

      const int msg_id = api.spd_say(self->connection_, SPD_TEXT, request.text.c_str());
      if (msg_id < 0) {
        std::scoped_lock lock(self->active_mutex_);
        self->active_id_.reset();
        self->active_sink_.reset();
        on_started(SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Failed, "speech-dispatcher failed to enqueue utterance"}));
        return;
      }

      {
        std::scoped_lock lock(self->active_mutex_);
        if (self->active_id_ && *self->active_id_ == id) {
          self->active_msg_id_ = static_cast<std::size_t>(msg_id);
        }
      }
      on_started(SpeechResult<void>::Success());
    });
  }

  void PauseSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    PostWorker([self = shared_from_this(), completion] {
      const auto& api = Speechd();
      if (!self->EnsureConnectedOnWorker() || !api.spd_pause) {
        completion.Complete(SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Unsupported, "Pause is not supported without speech-dispatcher"}));
        return;
      }
      api.spd_pause(self->connection_);
      completion.Complete(SpeechResult<void>::Success());
    });
  }

  void ResumeSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    PostWorker([self = shared_from_this(), completion] {
      const auto& api = Speechd();
      if (!self->EnsureConnectedOnWorker() || !api.spd_resume) {
        completion.Complete(SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Unsupported, "Resume is not supported without speech-dispatcher"}));
        return;
      }
      api.spd_resume(self->connection_);
      completion.Complete(SpeechResult<void>::Success());
    });
  }

  void StopActiveUtterance() noexcept override {
    {
      std::scoped_lock lock(active_mutex_);
      active_id_.reset();
      active_sink_.reset();
      active_msg_id_ = 0;
    }
    PostWorker([self = weak_from_this()] {
      if (const auto locked = self.lock(); locked && locked->connection_) {
        Speechd().spd_cancel(locked->connection_);
      }
    });
  }

  void Shutdown() noexcept override {
    {
      std::scoped_lock lock(active_mutex_);
      active_id_.reset();
      active_sink_.reset();
      active_msg_id_ = 0;
    }
    {
      std::scoped_lock lock(queue_mutex_);
      if (stopping_) {
        return;
      }
      stopping_ = true;
    }
    queue_cv_.notify_one();
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
      worker_.join();
    }
  }

  void HandleSpeechdEvent(std::size_t msg_id, SpdNotificationType type) {
    std::optional<UtteranceId> uid;
    std::shared_ptr<PlatformUtteranceSink> sink;
    {
      std::scoped_lock lock(active_mutex_);
      if (!active_id_ || !active_sink_) {
        return;
      }
      if (active_msg_id_ != 0 && active_msg_id_ != msg_id) {
        return;
      }
      uid = active_id_;
      sink = active_sink_;
      if (type == SPD_EVENT_END || type == SPD_EVENT_CANCEL) {
        active_id_.reset();
        active_sink_.reset();
        active_msg_id_ = 0;
      }
    }
    if (!uid || !sink) {
      return;
    }
    switch (type) {
      case SPD_EVENT_BEGIN:
        sink->OnStart(*uid);
        break;
      case SPD_EVENT_PAUSE:
        sink->OnPause(*uid);
        break;
      case SPD_EVENT_RESUME:
        sink->OnResume(*uid);
        break;
      case SPD_EVENT_END:
        sink->OnFinish(UtteranceOutcome{*uid, UtteranceEndReason::Completed, std::nullopt});
        break;
      case SPD_EVENT_CANCEL:
        sink->OnFinish(UtteranceOutcome{*uid, UtteranceEndReason::Interrupted, std::nullopt});
        break;
      default:
        break;
    }
  }

private:
  static void OnSpeechdNotification(std::size_t msg_id, std::size_t, SpdNotificationType type) {
    std::shared_ptr<LinuxSpeechBackend> backend;
    {
      std::scoped_lock lock(g_speechd_registry_mutex);
      backend = g_active_speechd_backend.lock();
    }
    if (backend) {
      backend->HandleSpeechdEvent(msg_id, type);
    }
  }

  bool EnsureConnectedOnWorker() {
    if (connection_) {
      return true;
    }
    const auto& api = Speechd();
    if (!api.Loaded()) {
      return false;
    }
    connection_ = api.spd_open("huxerui-speech", "main", nullptr, SPD_MODE_THREADED);
    if (!connection_) {
      return false;
    }
    {
      std::scoped_lock lock(g_speechd_registry_mutex);
      g_active_speechd_backend = shared_from_this();
    }
    connection_->callback_begin = &OnSpeechdNotification;
    connection_->callback_end = &OnSpeechdNotification;
    connection_->callback_cancel = &OnSpeechdNotification;
    connection_->callback_pause = &OnSpeechdNotification;
    connection_->callback_resume = &OnSpeechdNotification;
    if (api.spd_set_notification_on) {
      api.spd_set_notification_on(connection_, SPD_BEGIN);
      api.spd_set_notification_on(connection_, SPD_END);
      api.spd_set_notification_on(connection_, SPD_CANCEL);
      api.spd_set_notification_on(connection_, SPD_PAUSE);
      api.spd_set_notification_on(connection_, SPD_RESUME);
    }
    return true;
  }

  void PostWorker(std::function<void()> task) {
    if (!task) {
      return;
    }
    {
      std::scoped_lock lock(queue_mutex_);
      if (stopping_) {
        return;
      }
      queue_.push_back(std::move(task));
    }
    queue_cv_.notify_one();
  }

  void WorkerLoop() {
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock lock(queue_mutex_);
        queue_cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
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
    if (connection_) {
      Speechd().spd_close(connection_);
      connection_ = nullptr;
    }
  }

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<std::function<void()>> queue_;
  bool stopping_ = false;
  std::thread worker_;

  SpdConnection* connection_ = nullptr;
  std::mutex active_mutex_;
  std::optional<UtteranceId> active_id_;
  std::shared_ptr<PlatformUtteranceSink> active_sink_;
  std::size_t active_msg_id_ = 0;
};

} // namespace

std::shared_ptr<PlatformSpeechBackend> CreatePlatformSpeechBackend(Runtime&) {
  return std::make_shared<LinuxSpeechBackend>();
}

} // namespace huxerui::speech::detail
