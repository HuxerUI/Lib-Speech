#include <emscripten/bind.h>
#include <emscripten/val.h>

#include "platform_speech.h"
#include "speech_utf.h"

#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace huxerui::speech::detail {
namespace {

using emscripten::val;

SpeechErrorCode MapWebKind(const std::string& kind) {
  if (kind == "unsupported") return SpeechErrorCode::Unsupported;
  if (kind == "unavailable") return SpeechErrorCode::Unavailable;
  if (kind == "permission") return SpeechErrorCode::PermissionDenied;
  if (kind == "network-required") return SpeechErrorCode::NetworkRequired;
  if (kind == "network") return SpeechErrorCode::NetworkFailed;
  if (kind == "no-speech") return SpeechErrorCode::NoSpeech;
  if (kind == "interrupted") return SpeechErrorCode::Interrupted;
  if (kind == "invalid") return SpeechErrorCode::InvalidArgument;
  return SpeechErrorCode::Failed;
}

val Bridge() {
  return val::global("__huxeruiSpeech");
}

class WebSpeechBackend;
std::weak_ptr<WebSpeechBackend> g_web_backend;

class WebRecognitionSession final : public PlatformRecognitionSession {
public:
  explicit WebRecognitionSession(std::uint32_t rec_id) : rec_id_(rec_id) {}

  ~WebRecognitionSession() override {
    Cancel();
  }

  void Finish(CallbackCompletion<SpeechResult<void>> completion) override {
    if (!closed_) {
      Bridge().call<void>("finishRecognition", rec_id_);
    }
    completion.Complete(SpeechResult<void>::Success());
  }

  void Cancel() noexcept override {
    if (closed_) {
      return;
    }
    closed_ = true;
    Bridge().call<void>("cancelRecognition", rec_id_);
  }

private:
  std::uint32_t rec_id_ = 0;
  bool closed_ = false;
};

class WebSpeechBackend final
    : public PlatformSpeechBackend,
      public std::enable_shared_from_this<WebSpeechBackend> {
public:
  void QueryRecognitionCapabilities(
      CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion) override {
    val info = Bridge().call<val>("queryRecognitionCapabilities");
    RecognitionCapabilities caps;
    caps.available = info["available"].as<bool>();
    caps.supports_streaming_interim = caps.available;
    caps.supports_on_device = false;
    caps.supports_continuous = caps.available;
    caps.supports_audio_level = false;
    caps.supports_auto_punctuation = false;
    caps.supports_contextual_phrases = false;
    caps.default_locale = info["defaultLocale"].as<std::string>();
    completion.Complete(SpeechResult<RecognitionCapabilities>::Success(std::move(caps)));
  }

  void QueryLocale(
      std::string locale, CallbackCompletion<SpeechResult<LocaleInfo>> completion) override {
    val info = Bridge().call<val>("queryRecognitionCapabilities");
    if (!info["available"].as<bool>()) {
      completion.Complete(SpeechResult<LocaleInfo>::Failure(
          SpeechError{SpeechErrorCode::Unsupported, "Web SpeechRecognition API is unavailable"}));
      return;
    }
    completion.Complete(SpeechResult<LocaleInfo>::Success(LocaleInfo{std::move(locale), {}, false}));
  }

  void CheckRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    completion.Complete(SpeechResult<RecognitionAccess>::Success(
        RecognitionAccess{SpeechAccess::Unknown, SpeechAccess::NotRequired}));
  }

  void RequestRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    // Browsers prompt for microphone permission when SpeechRecognition.start() runs from a user gesture.
    completion.Complete(SpeechResult<RecognitionAccess>::Success(
        RecognitionAccess{SpeechAccess::NotDetermined, SpeechAccess::NotRequired}));
  }

  void StartRecognition(
      RecognitionOptions options,
      std::shared_ptr<PlatformRecognitionSink> sink,
      CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) override {
    const std::uint32_t rec_id = ++next_id_;
    val js_opts = val::object();
    js_opts.set("locale", options.locale ? val(*options.locale) : val(""));
    js_opts.set("interimResults", options.interim_results);
    js_opts.set("continuous", options.continuous);
    js_opts.set("maxAlternatives", options.max_alternatives);
    js_opts.set("requireOnDevice", options.offline == OfflinePolicy::RequireOnDevice);

    active_rec_id_ = rec_id;
    active_rec_sink_ = std::move(sink);

    val res = Bridge().call<val>("startRecognition", rec_id, js_opts);
    if (!res["ok"].as<bool>()) {
      active_rec_id_ = 0;
      active_rec_sink_.reset();
      completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
          SpeechError{MapWebKind(res["kind"].as<std::string>()), res["message"].as<std::string>()}));
      return;
    }

    auto session = std::make_shared<WebRecognitionSession>(rec_id);
    completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Success(
        std::move(session)));
  }

  void QuerySynthesisCapabilities(
      CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion) override {
    const std::uint32_t req_id = ++next_id_;
    pending_tts_caps_.emplace(req_id, completion);
    Bridge().call<void>("querySynthesisCapabilities", req_id);
  }

  void ListVoices(
      std::optional<std::string> locale_filter,
      CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) override {
    const std::uint32_t req_id = ++next_id_;
    pending_voice_lists_.emplace(req_id, PendingVoiceList{std::move(locale_filter), completion});
    Bridge().call<void>("listVoices", req_id);
  }

  void StartUtterance(
      UtteranceId id,
      UtteranceRequest request,
      std::shared_ptr<PlatformUtteranceSink> sink,
      std::function<void(SpeechResult<void>)> on_started) override {
    val js_req = val::object();
    js_req.set("text", request.text);
    js_req.set("locale", request.locale ? val(*request.locale) : val(""));
    js_req.set("voiceId", request.voice_id ? val(*request.voice_id) : val(""));
    js_req.set("rate", request.rate);
    js_req.set("pitch", request.pitch);
    js_req.set("volume", request.volume);
    js_req.set("requireOffline", request.require_offline);

    active_tts_id_ = id;
    active_tts_text_ = request.text;
    active_tts_sink_ = std::move(sink);

    val res = Bridge().call<val>("startUtterance", static_cast<double>(id.value), js_req);
    if (!res["ok"].as<bool>()) {
      active_tts_id_.reset();
      active_tts_text_.clear();
      active_tts_sink_.reset();
      on_started(SpeechResult<void>::Failure(
          SpeechError{MapWebKind(res["kind"].as<std::string>()), res["message"].as<std::string>()}));
      return;
    }
    on_started(SpeechResult<void>::Success());
  }

  void PauseSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    if (!Bridge().call<bool>("pauseTts")) {
      completion.Complete(SpeechResult<void>::Failure(
          SpeechError{SpeechErrorCode::Unsupported, "Web speechSynthesis is unavailable"}));
      return;
    }
    completion.Complete(SpeechResult<void>::Success());
  }

  void ResumeSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    if (!Bridge().call<bool>("resumeTts")) {
      completion.Complete(SpeechResult<void>::Failure(
          SpeechError{SpeechErrorCode::Unsupported, "Web speechSynthesis is unavailable"}));
      return;
    }
    completion.Complete(SpeechResult<void>::Success());
  }

  void StopActiveUtterance() noexcept override {
    active_tts_id_.reset();
    active_tts_text_.clear();
    active_tts_sink_.reset();
    Bridge().call<void>("stopTts");
  }

  void Shutdown() noexcept override {
    if (active_rec_id_ != 0) {
      Bridge().call<void>("cancelRecognition", active_rec_id_);
      active_rec_id_ = 0;
      active_rec_sink_.reset();
    }
    StopActiveUtterance();
  }

  void OnRecListening(std::uint32_t rec_id) {
    if (active_rec_id_ == rec_id && active_rec_sink_) {
      active_rec_sink_->OnStateChanged(RecognitionState::Listening);
    }
  }

  void OnRecResult(
      std::uint32_t rec_id, std::uint32_t segment_id, bool is_final, const val& texts, const val& confs) {
    if (active_rec_id_ != rec_id || !active_rec_sink_) {
      return;
    }
    const auto count = texts["length"].as<std::size_t>();
    if (count == 0) {
      return;
    }
    RecognitionResult res;
    res.segment_id = segment_id;
    res.is_final = is_final;
    res.text = texts[0].as<std::string>();
    const float c0 = confs[0].as<float>();
    if (c0 >= 0.0F) {
      res.confidence = c0;
    }
    for (std::size_t i = 1; i < count; ++i) {
      const float ci = confs[i].as<float>();
      res.alternatives.push_back(RecognitionAlternative{
          texts[i].as<std::string>(), ci >= 0.0F ? std::optional<float>(ci) : std::nullopt});
    }
    active_rec_sink_->OnResult(std::move(res));
  }

  void OnRecEnded(
      std::uint32_t rec_id, bool stopped_by_caller, const std::string& kind,
      const std::string& message, const std::string& raw_code) {
    if (active_rec_id_ != rec_id) {
      return;
    }
    active_rec_id_ = 0;
    auto sink = std::exchange(active_rec_sink_, nullptr);
    if (!sink) {
      return;
    }
    if (kind == "ok") {
      sink->OnEnded(RecognitionEnded{
          stopped_by_caller ? RecognitionEndReason::StoppedByCaller : RecognitionEndReason::Completed,
          std::nullopt});
    } else if (kind == "interrupted") {
      sink->OnEnded(RecognitionEnded{
          RecognitionEndReason::Interrupted,
          SpeechError{SpeechErrorCode::Interrupted, message, raw_code}});
    } else {
      sink->OnEnded(RecognitionEnded{
          RecognitionEndReason::Failed,
          SpeechError{MapWebKind(kind), message, raw_code}});
    }
  }

  void OnTtsCaps(std::uint32_t req_id, bool available, const std::string& default_voice_id) {
    const auto it = pending_tts_caps_.find(req_id);
    if (it == pending_tts_caps_.end()) {
      return;
    }
    auto completion = it->second;
    pending_tts_caps_.erase(it);
    SynthesisCapabilities caps;
    caps.available = available;
    caps.supports_pause = available;
    caps.supports_word_progress = available;
    caps.supports_pitch = available;
    caps.supports_rate = available;
    caps.default_voice_id = default_voice_id;
    completion.Complete(SpeechResult<SynthesisCapabilities>::Success(std::move(caps)));
  }

  void OnTtsVoices(std::uint32_t req_id, const val& payload) {
    const auto it = pending_voice_lists_.find(req_id);
    if (it == pending_voice_lists_.end()) {
      return;
    }
    auto req = std::move(it->second);
    pending_voice_lists_.erase(it);

    const auto count = payload["length"].as<std::size_t>();
    std::vector<VoiceInfo> voices;
    voices.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      val item = payload[i];
      const std::string loc = item["locale"].as<std::string>();
      if (req.filter && !req.filter->empty() && !LocaleMatchesFilter(loc, *req.filter)) {
        continue;
      }
      VoiceInfo info;
      info.id = item["id"].as<std::string>();
      info.name = item["name"].as<std::string>();
      info.locale = loc;
      info.is_default = item["isDefault"].as<bool>();
      info.requires_network = item["requiresNetwork"].as<bool>();
      voices.push_back(std::move(info));
    }
    req.completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(voices)));
  }

  void OnTtsStart(double uid_d) {
    const auto uid = static_cast<std::uint64_t>(uid_d);
    if (active_tts_id_ && active_tts_id_->value == uid && active_tts_sink_) {
      active_tts_sink_->OnStart(*active_tts_id_);
    }
  }

  void OnTtsProgress(double uid_d, std::uint32_t char_index, std::uint32_t char_len, double elapsed_ms) {
    const auto uid = static_cast<std::uint64_t>(uid_d);
    if (!active_tts_id_ || active_tts_id_->value != uid || !active_tts_sink_) {
      return;
    }
    const auto [utf8_off, utf8_len] = Utf16RangeToUtf8(active_tts_text_, char_index, char_len);
    std::optional<std::chrono::milliseconds> elapsed;
    if (std::isfinite(elapsed_ms) && elapsed_ms >= 0.0) {
      elapsed = std::chrono::milliseconds(static_cast<std::int64_t>(std::llround(elapsed_ms)));
    }
    active_tts_sink_->OnProgress(SpeechProgress{*active_tts_id_, utf8_off, utf8_len, elapsed});
  }

  void OnTtsPause(double uid_d) {
    const auto uid = static_cast<std::uint64_t>(uid_d);
    if (active_tts_id_ && active_tts_id_->value == uid && active_tts_sink_) {
      active_tts_sink_->OnPause(*active_tts_id_);
    }
  }

  void OnTtsResume(double uid_d) {
    const auto uid = static_cast<std::uint64_t>(uid_d);
    if (active_tts_id_ && active_tts_id_->value == uid && active_tts_sink_) {
      active_tts_sink_->OnResume(*active_tts_id_);
    }
  }

  void OnTtsFinish(
      double uid_d, const std::string& reason_str, const std::string& kind, const std::string& message) {
    const auto uid = static_cast<std::uint64_t>(uid_d);
    if (!active_tts_id_ || active_tts_id_->value != uid) {
      return;
    }
    active_tts_id_.reset();
    active_tts_text_.clear();
    auto sink = std::exchange(active_tts_sink_, nullptr);
    if (!sink) {
      return;
    }
    UtteranceEndReason reason = UtteranceEndReason::Completed;
    std::optional<SpeechError> err;
    if (reason_str == "interrupted") {
      reason = UtteranceEndReason::Interrupted;
    } else if (reason_str == "failed") {
      reason = UtteranceEndReason::Failed;
      err = SpeechError{MapWebKind(kind), message};
    }
    sink->OnFinish(UtteranceOutcome{UtteranceId{uid}, reason, std::move(err)});
  }

private:
  struct PendingVoiceList {
    std::optional<std::string> filter;
    CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion;
  };

  std::uint32_t next_id_ = 0;
  std::uint32_t active_rec_id_ = 0;
  std::shared_ptr<PlatformRecognitionSink> active_rec_sink_;

  std::map<std::uint32_t, CallbackCompletion<SpeechResult<SynthesisCapabilities>>> pending_tts_caps_;
  std::map<std::uint32_t, PendingVoiceList> pending_voice_lists_;
  std::optional<UtteranceId> active_tts_id_;
  std::string active_tts_text_;
  std::shared_ptr<PlatformUtteranceSink> active_tts_sink_;
};

void WebOnRecListening(std::uint32_t id) {
  if (const auto b = g_web_backend.lock()) b->OnRecListening(id);
}
void WebOnRecResult(std::uint32_t id, std::uint32_t seg, bool fin, val texts, val confs) {
  if (const auto b = g_web_backend.lock()) b->OnRecResult(id, seg, fin, texts, confs);
}
void WebOnRecEnded(std::uint32_t id, bool stopped, std::string kind, std::string msg, std::string raw) {
  if (const auto b = g_web_backend.lock()) b->OnRecEnded(id, stopped, kind, msg, raw);
}
void WebOnTtsCaps(std::uint32_t req_id, bool avail, std::string def_id) {
  if (const auto b = g_web_backend.lock()) b->OnTtsCaps(req_id, avail, def_id);
}
void WebOnTtsVoices(std::uint32_t req_id, val payload) {
  if (const auto b = g_web_backend.lock()) b->OnTtsVoices(req_id, payload);
}
void WebOnTtsStart(double uid) {
  if (const auto b = g_web_backend.lock()) b->OnTtsStart(uid);
}
void WebOnTtsProgress(double uid, std::uint32_t idx, std::uint32_t len, double elapsed) {
  if (const auto b = g_web_backend.lock()) b->OnTtsProgress(uid, idx, len, elapsed);
}
void WebOnTtsPause(double uid) {
  if (const auto b = g_web_backend.lock()) b->OnTtsPause(uid);
}
void WebOnTtsResume(double uid) {
  if (const auto b = g_web_backend.lock()) b->OnTtsResume(uid);
}
void WebOnTtsFinish(double uid, std::string reason, std::string kind, std::string msg) {
  if (const auto b = g_web_backend.lock()) b->OnTtsFinish(uid, reason, kind, msg);
}

EMSCRIPTEN_BINDINGS(huxerui_speech_web) {
  emscripten::function("huxeruiSpeechOnRecListening", &WebOnRecListening);
  emscripten::function("huxeruiSpeechOnRecResult", &WebOnRecResult);
  emscripten::function("huxeruiSpeechOnRecEnded", &WebOnRecEnded);
  emscripten::function("huxeruiSpeechOnTtsCaps", &WebOnTtsCaps);
  emscripten::function("huxeruiSpeechOnTtsVoices", &WebOnTtsVoices);
  emscripten::function("huxeruiSpeechOnTtsStart", &WebOnTtsStart);
  emscripten::function("huxeruiSpeechOnTtsProgress", &WebOnTtsProgress);
  emscripten::function("huxeruiSpeechOnTtsPause", &WebOnTtsPause);
  emscripten::function("huxeruiSpeechOnTtsResume", &WebOnTtsResume);
  emscripten::function("huxeruiSpeechOnTtsFinish", &WebOnTtsFinish);
}

} // namespace

std::shared_ptr<PlatformSpeechBackend> CreatePlatformSpeechBackend(Runtime&) {
  auto backend = std::make_shared<WebSpeechBackend>();
  g_web_backend = backend;
  return backend;
}

} // namespace huxerui::speech::detail
