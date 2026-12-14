#include "platform_speech.h"
#include "speech_utf.h"

#include <huxerui/android/platform_registry.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace huxerui::speech::detail {
namespace {

class JniThread final {
public:
  explicit JniThread(JavaVM* vm) : vm_(vm) {
    if (!vm_) {
      return;
    }
    void* current = nullptr;
    const auto status = vm_->GetEnv(&current, JNI_VERSION_1_6);
    if (status == JNI_OK) {
      env = static_cast<JNIEnv*>(current);
    } else if (status == JNI_EDETACHED) {
      attached_ = (vm_->AttachCurrentThread(&env, nullptr) == JNI_OK);
    }
  }

  ~JniThread() {
    if (attached_ && vm_) {
      vm_->DetachCurrentThread();
    }
  }

  JNIEnv* env = nullptr;

private:
  JavaVM* vm_ = nullptr;
  bool attached_ = false;
};

void CheckJni(JNIEnv* env) {
  if (env && env->ExceptionCheck()) {
    env->ExceptionClear();
    throw std::runtime_error("Android speech JNI call threw an exception");
  }
}

std::string FromJString(JNIEnv* env, jstring value) {
  if (!env || !value) {
    return {};
  }
  const char* chars = env->GetStringUTFChars(value, nullptr);
  if (!chars) {
    return {};
  }
  std::string out(chars);
  env->ReleaseStringUTFChars(value, chars);
  return out;
}

SpeechErrorCode DecodeErrorCode(jint code) {
  switch (code) {
    case 1: return SpeechErrorCode::Unsupported;
    case 2: return SpeechErrorCode::Unavailable;
    case 3: return SpeechErrorCode::PermissionDenied;
    case 4: return SpeechErrorCode::Busy;
    case 5: return SpeechErrorCode::InvalidArgument;
    case 6: return SpeechErrorCode::NetworkRequired;
    case 7: return SpeechErrorCode::NetworkFailed;
    case 8: return SpeechErrorCode::NoSpeech;
    case 9: return SpeechErrorCode::NoMatch;
    case 10: return SpeechErrorCode::Interrupted;
    default: return SpeechErrorCode::Failed;
  }
}

VoiceQuality MapAndroidVoiceQuality(jint quality) {
  if (quality >= 500) {
    return VoiceQuality::Premium;
  }
  if (quality >= 400) {
    return VoiceQuality::Enhanced;
  }
  return VoiceQuality::Default;
}

android::LocalRef<jclass> LoadBridgeClass(JNIEnv* env, jobject context) {
  const android::LocalRef<jclass> ctx_cls(env, env->GetObjectClass(context));
  const auto get_loader = env->GetMethodID(ctx_cls.Get(), "getClassLoader", "()Ljava/lang/ClassLoader;");
  CheckJni(env);
  const android::LocalRef<jobject> loader(env, env->CallObjectMethod(context, get_loader));
  CheckJni(env);
  const android::LocalRef<jclass> loader_cls(env, env->GetObjectClass(loader.Get()));
  const auto load_class =
      env->GetMethodID(loader_cls.Get(), "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
  CheckJni(env);
  const auto class_name = android::Utf8ToJavaString(env, "org.huxerui.lib.speech.AndroidSpeechBridge");
  android::LocalRef<jclass> bridge_cls(
      env, static_cast<jclass>(env->CallObjectMethod(loader.Get(), load_class, class_name.Get())));
  CheckJni(env);
  return bridge_cls;
}

class AndroidSpeechBackend;

std::mutex g_android_registry_mutex;
std::map<std::int64_t, std::weak_ptr<AndroidSpeechBackend>> g_android_backends;
std::atomic<std::int64_t> g_next_android_handle{1};

std::shared_ptr<AndroidSpeechBackend> LookupBackend(jlong handle) {
  std::scoped_lock lock(g_android_registry_mutex);
  const auto it = g_android_backends.find(handle);
  return it != g_android_backends.end() ? it->second.lock() : nullptr;
}

class AndroidRecognitionSession final : public PlatformRecognitionSession {
public:
  AndroidRecognitionSession(std::weak_ptr<AndroidSpeechBackend> backend, std::int64_t rec_id)
      : backend_(std::move(backend)), rec_id_(rec_id) {}

  ~AndroidRecognitionSession() override {
    Cancel();
  }

  void Finish(CallbackCompletion<SpeechResult<void>> completion) override;
  void Cancel() noexcept override;

private:
  std::weak_ptr<AndroidSpeechBackend> backend_;
  std::int64_t rec_id_ = 0;
  std::atomic<bool> closed_{false};
};

class AndroidSpeechBackend final
    : public PlatformSpeechBackend,
      public std::enable_shared_from_this<AndroidSpeechBackend> {
public:
  explicit AndroidSpeechBackend(const android::PlatformEnv& platform)
      : handle_id_(g_next_android_handle.fetch_add(1)) {
    if (!platform.jni || !platform.context || platform.jni->GetJavaVM(&vm_) != JNI_OK) {
      throw std::runtime_error("Cannot initialize Android speech bridge without JavaVM/Context");
    }
    JNIEnv* env = platform.jni;
    auto bridge_cls = LoadBridgeClass(env, platform.context);
    RegisterNativeCallbacks(env, bridge_cls.Get());

    const auto ctor = env->GetMethodID(bridge_cls.Get(), "<init>", "(Landroid/content/Context;J)V");
    CheckJni(env);
    const android::LocalRef<jobject> instance(
        env, env->NewObject(bridge_cls.Get(), ctor, platform.context, static_cast<jlong>(handle_id_)));
    CheckJni(env);
    bridge_ = env->NewGlobalRef(instance.Get());
    CheckJni(env);

    has_mic_perm_ = env->GetMethodID(bridge_cls.Get(), "hasRecordAudioPermission", "()Z");
    is_rec_avail_ = env->GetMethodID(bridge_cls.Get(), "isRecognitionAvailable", "()Z");
    is_on_device_ = env->GetMethodID(bridge_cls.Get(), "isOnDeviceRecognitionAvailable", "()Z");
    get_default_locale_ = env->GetMethodID(bridge_cls.Get(), "getDefaultLocale", "()Ljava/lang/String;");
    query_rec_locales_ = env->GetMethodID(bridge_cls.Get(), "queryRecognitionLocales", "(J)V");
    start_rec_ = env->GetMethodID(
        bridge_cls.Get(), "startRecognition", "(JLjava/lang/String;ZIZZI[Ljava/lang/String;I)V");
    finish_rec_ = env->GetMethodID(bridge_cls.Get(), "finishRecognition", "(J)V");
    cancel_rec_ = env->GetMethodID(bridge_cls.Get(), "cancelRecognition", "(J)V");
    query_tts_caps_ = env->GetMethodID(bridge_cls.Get(), "queryTtsCapabilities", "(J)V");
    list_tts_voices_ = env->GetMethodID(bridge_cls.Get(), "listTtsVoices", "(J)V");
    start_utterance_ = env->GetMethodID(
        bridge_cls.Get(), "startUtterance", "(JLjava/lang/String;Ljava/lang/String;Ljava/lang/String;FFFZ)V");
    stop_tts_ = env->GetMethodID(bridge_cls.Get(), "stopTts", "()V");
    shutdown_method_ = env->GetMethodID(bridge_cls.Get(), "shutdown", "()V");
    CheckJni(env);
  }

  void RegisterInGlobalTable() {
    std::scoped_lock lock(g_android_registry_mutex);
    g_android_backends[handle_id_] = weak_from_this();
  }

  ~AndroidSpeechBackend() override {
    Shutdown();
  }

  void QueryRecognitionCapabilities(
      CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion) override {
    JniThread jni(vm_);
    if (!jni.env || !bridge_) {
      completion.Complete(SpeechResult<RecognitionCapabilities>::Failure(
          SpeechError{SpeechErrorCode::Closed, "Android speech bridge is unavailable"}));
      return;
    }
    const bool available = jni.env->CallBooleanMethod(bridge_, is_rec_avail_) == JNI_TRUE;
    const bool on_device = jni.env->CallBooleanMethod(bridge_, is_on_device_) == JNI_TRUE;
    const android::LocalRef<jstring> def_str(
        jni.env, static_cast<jstring>(jni.env->CallObjectMethod(bridge_, get_default_locale_)));
    CheckJni(jni.env);

    RecognitionCapabilities caps;
    caps.available = available;
    caps.supports_streaming_interim = available;
    caps.supports_on_device = on_device;
    caps.supports_continuous = false;
    caps.supports_audio_level = available;
    caps.supports_auto_punctuation = on_device;
    caps.supports_contextual_phrases = on_device;
    caps.default_locale = FromJString(jni.env, def_str.Get());

    const auto req_id = next_request_id_.fetch_add(1);
    {
      std::scoped_lock lock(mutex_);
      pending_rec_caps_.emplace(req_id, PendingRecCaps{std::move(caps), completion});
    }
    jni.env->CallVoidMethod(bridge_, query_rec_locales_, static_cast<jlong>(req_id));
    CheckJni(jni.env);
  }

  void QueryLocale(
      std::string locale, CallbackCompletion<SpeechResult<LocaleInfo>> completion) override {
    JniThread jni(vm_);
    if (!jni.env || !bridge_) {
      completion.Complete(SpeechResult<LocaleInfo>::Failure(
          SpeechError{SpeechErrorCode::Closed, "Android speech bridge is unavailable"}));
      return;
    }
    const bool available = jni.env->CallBooleanMethod(bridge_, is_rec_avail_) == JNI_TRUE;
    if (!available) {
      completion.Complete(SpeechResult<LocaleInfo>::Failure(
          SpeechError{SpeechErrorCode::Unavailable, "No Android speech recognizer available"}));
      return;
    }
    const auto req_id = next_request_id_.fetch_add(1);
    {
      std::scoped_lock lock(mutex_);
      pending_locale_queries_.emplace(req_id, PendingLocaleQuery{std::move(locale), completion});
    }
    jni.env->CallVoidMethod(bridge_, query_rec_locales_, static_cast<jlong>(req_id));
    CheckJni(jni.env);
  }

  void CheckRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    JniThread jni(vm_);
    if (!jni.env || !bridge_) {
      completion.Complete(SpeechResult<RecognitionAccess>::Failure(
          SpeechError{SpeechErrorCode::Closed, "Android speech bridge is unavailable"}));
      return;
    }
    const bool granted = jni.env->CallBooleanMethod(bridge_, has_mic_perm_) == JNI_TRUE;
    CheckJni(jni.env);
    completion.Complete(SpeechResult<RecognitionAccess>::Success(RecognitionAccess{
        granted ? SpeechAccess::Granted : SpeechAccess::Denied,
        SpeechAccess::NotRequired,
    }));
  }

  void RequestRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    // On Android, applications request Permission::Microphone via ApplicationHandle::RequestPermissionAsync().
    CheckRecognitionAccess(completion);
  }

  void StartRecognition(
      RecognitionOptions options,
      std::shared_ptr<PlatformRecognitionSink> sink,
      CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) override {
    JniThread jni(vm_);
    if (!jni.env || !bridge_) {
      completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
          SpeechError{SpeechErrorCode::Closed, "Android speech bridge is unavailable"}));
      return;
    }
    const auto rec_id = next_request_id_.fetch_add(1);
    {
      std::scoped_lock lock(mutex_);
      pending_rec_start_ = PendingRecStart{rec_id, sink, completion};
      active_rec_id_ = rec_id;
      active_rec_sink_ = std::move(sink);
    }

    const android::LocalRef<jstring> loc_str(
        jni.env,
        options.locale ? android::Utf8ToJavaString(jni.env, *options.locale).Release() : nullptr);
    const android::LocalRef<jclass> str_cls(jni.env, jni.env->FindClass("java/lang/String"));
    android::LocalRef<jobjectArray> phrases_arr(
        jni.env,
        jni.env->NewObjectArray(
            static_cast<jsize>(options.contextual_phrases.size()), str_cls.Get(), nullptr));
    for (std::size_t i = 0; i < options.contextual_phrases.size(); ++i) {
      auto item = android::Utf8ToJavaString(jni.env, options.contextual_phrases[i]);
      jni.env->SetObjectArrayElement(phrases_arr.Get(), static_cast<jsize>(i), item.Get());
    }

    const jint offline_int = (options.offline == OfflinePolicy::RequireOnDevice) ? 1 : 0;
    const jint timeout_ms = options.silence_timeout
        ? static_cast<jint>(options.silence_timeout->count())
        : 0;

    jni.env->CallVoidMethod(
        bridge_,
        start_rec_,
        static_cast<jlong>(rec_id),
        loc_str.Get(),
        static_cast<jboolean>(options.interim_results ? JNI_TRUE : JNI_FALSE),
        offline_int,
        static_cast<jboolean>(options.auto_punctuation ? JNI_TRUE : JNI_FALSE),
        static_cast<jboolean>(options.monitor_audio_level ? JNI_TRUE : JNI_FALSE),
        static_cast<jint>(options.max_alternatives),
        phrases_arr.Get(),
        timeout_ms);
    CheckJni(jni.env);
  }

  void FinishRecognitionId(std::int64_t rec_id, CallbackCompletion<SpeechResult<void>> completion) {
    JniThread jni(vm_);
    if (!jni.env || !bridge_) {
      completion.Complete(SpeechResult<void>::Success());
      return;
    }
    jni.env->CallVoidMethod(bridge_, finish_rec_, static_cast<jlong>(rec_id));
    if (jni.env->ExceptionCheck()) {
      jni.env->ExceptionClear();
    }
    completion.Complete(SpeechResult<void>::Success());
  }

  void CancelRecognitionId(std::int64_t rec_id) noexcept {
    {
      std::scoped_lock lock(mutex_);
      if (active_rec_id_ == rec_id) {
        active_rec_id_ = 0;
        active_rec_sink_.reset();
      }
    }
    JniThread jni(vm_);
    if (jni.env && bridge_) {
      jni.env->CallVoidMethod(bridge_, cancel_rec_, static_cast<jlong>(rec_id));
      if (jni.env->ExceptionCheck()) {
        jni.env->ExceptionClear();
      }
    }
  }

  void QuerySynthesisCapabilities(
      CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion) override {
    JniThread jni(vm_);
    if (!jni.env || !bridge_) {
      completion.Complete(SpeechResult<SynthesisCapabilities>::Failure(
          SpeechError{SpeechErrorCode::Closed, "Android speech bridge is unavailable"}));
      return;
    }
    const auto req_id = next_request_id_.fetch_add(1);
    {
      std::scoped_lock lock(mutex_);
      pending_tts_caps_.emplace(req_id, completion);
    }
    jni.env->CallVoidMethod(bridge_, query_tts_caps_, static_cast<jlong>(req_id));
    CheckJni(jni.env);
  }

  void ListVoices(
      std::optional<std::string> locale_filter,
      CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) override {
    JniThread jni(vm_);
    if (!jni.env || !bridge_) {
      completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Failure(
          SpeechError{SpeechErrorCode::Closed, "Android speech bridge is unavailable"}));
      return;
    }
    const auto req_id = next_request_id_.fetch_add(1);
    {
      std::scoped_lock lock(mutex_);
      pending_voice_lists_.emplace(req_id, PendingVoiceList{std::move(locale_filter), completion});
    }
    jni.env->CallVoidMethod(bridge_, list_tts_voices_, static_cast<jlong>(req_id));
    CheckJni(jni.env);
  }

  void StartUtterance(
      UtteranceId id,
      UtteranceRequest request,
      std::shared_ptr<PlatformUtteranceSink> sink,
      std::function<void(SpeechResult<void>)> on_started) override {
    JniThread jni(vm_);
    if (!jni.env || !bridge_) {
      on_started(SpeechResult<void>::Failure(
          SpeechError{SpeechErrorCode::Closed, "Android speech bridge is unavailable"}));
      return;
    }
    {
      std::scoped_lock lock(mutex_);
      active_tts_id_ = id;
      active_tts_text_ = request.text;
      active_tts_sink_ = std::move(sink);
      pending_tts_starts_[id.value] = std::move(on_started);
    }
    const auto text_str = android::Utf8ToJavaString(jni.env, request.text);
    const android::LocalRef<jstring> loc_str(
        jni.env,
        request.locale ? android::Utf8ToJavaString(jni.env, *request.locale).Release() : nullptr);
    const android::LocalRef<jstring> voice_str(
        jni.env,
        request.voice_id ? android::Utf8ToJavaString(jni.env, *request.voice_id).Release() : nullptr);

    jni.env->CallVoidMethod(
        bridge_,
        start_utterance_,
        static_cast<jlong>(id.value),
        text_str.Get(),
        loc_str.Get(),
        voice_str.Get(),
        static_cast<jfloat>(request.rate),
        static_cast<jfloat>(request.pitch),
        static_cast<jfloat>(request.volume),
        static_cast<jboolean>(request.require_offline ? JNI_TRUE : JNI_FALSE));
    CheckJni(jni.env);
  }

  void PauseSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    completion.Complete(SpeechResult<void>::Failure(SpeechError{
        SpeechErrorCode::Unsupported,
        "Android TextToSpeech does not natively support mid-utterance pause"}));
  }

  void ResumeSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    completion.Complete(SpeechResult<void>::Failure(SpeechError{
        SpeechErrorCode::Unsupported,
        "Android TextToSpeech does not natively support mid-utterance resume"}));
  }

  void StopActiveUtterance() noexcept override {
    {
      std::scoped_lock lock(mutex_);
      active_tts_id_.reset();
      active_tts_text_.clear();
      active_tts_sink_.reset();
    }
    JniThread jni(vm_);
    if (jni.env && bridge_) {
      jni.env->CallVoidMethod(bridge_, stop_tts_);
      if (jni.env->ExceptionCheck()) {
        jni.env->ExceptionClear();
      }
    }
  }

  void Shutdown() noexcept override {
    {
      std::scoped_lock lock(g_android_registry_mutex);
      g_android_backends.erase(handle_id_);
    }
    JniThread jni(vm_);
    if (jni.env && bridge_) {
      jni.env->CallVoidMethod(bridge_, shutdown_method_);
      if (jni.env->ExceptionCheck()) {
        jni.env->ExceptionClear();
      }
      jni.env->DeleteGlobalRef(bridge_);
      bridge_ = nullptr;
    }
  }

  void OnRecognitionLocales(std::int64_t request_id, std::vector<LocaleInfo> locales) {
    std::optional<PendingRecCaps> caps_req;
    std::optional<PendingLocaleQuery> loc_req;
    {
      std::scoped_lock lock(mutex_);
      if (const auto it = pending_rec_caps_.find(request_id); it != pending_rec_caps_.end()) {
        caps_req = std::move(it->second);
        pending_rec_caps_.erase(it);
      } else if (const auto lit = pending_locale_queries_.find(request_id);
                 lit != pending_locale_queries_.end()) {
        loc_req = std::move(lit->second);
        pending_locale_queries_.erase(lit);
      }
    }
    if (caps_req) {
      caps_req->caps.locales = std::move(locales);
      caps_req->completion.Complete(SpeechResult<RecognitionCapabilities>::Success(std::move(caps_req->caps)));
      return;
    }
    if (loc_req) {
      for (const auto& item : locales) {
        if (LocaleMatchesFilter(item.id, loc_req->locale)) {
          loc_req->completion.Complete(SpeechResult<LocaleInfo>::Success(item));
          return;
        }
      }
      loc_req->completion.Complete(SpeechResult<LocaleInfo>::Success(
          LocaleInfo{loc_req->locale, {}, false}));
    }
  }

  void OnRecognitionStartResult(std::int64_t rec_id, jint error_code, std::string message) {
    std::optional<PendingRecStart> pending;
    {
      std::scoped_lock lock(mutex_);
      if (pending_rec_start_ && pending_rec_start_->rec_id == rec_id) {
        pending = std::move(pending_rec_start_);
        pending_rec_start_.reset();
      }
      if (error_code != 0 && active_rec_id_ == rec_id) {
        active_rec_id_ = 0;
        active_rec_sink_.reset();
      }
    }
    if (!pending) {
      return;
    }
    if (error_code != 0) {
      pending->completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
          SpeechError{DecodeErrorCode(error_code), std::move(message)}));
      return;
    }
    auto session = std::make_shared<AndroidRecognitionSession>(weak_from_this(), rec_id);
    pending->completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Success(
        std::move(session)));
  }

  void OnRecognitionListening(std::int64_t rec_id) {
    std::shared_ptr<PlatformRecognitionSink> sink;
    {
      std::scoped_lock lock(mutex_);
      if (active_rec_id_ == rec_id) {
        sink = active_rec_sink_;
      }
    }
    if (sink) {
      sink->OnStateChanged(RecognitionState::Listening);
    }
  }

  void OnRecognitionAudioLevel(std::int64_t rec_id, float level) {
    std::shared_ptr<PlatformRecognitionSink> sink;
    {
      std::scoped_lock lock(mutex_);
      if (active_rec_id_ == rec_id) {
        sink = active_rec_sink_;
      }
    }
    if (sink) {
      sink->OnAudioLevel(level);
    }
  }

  void OnRecognitionResult(std::int64_t rec_id, RecognitionResult result) {
    std::shared_ptr<PlatformRecognitionSink> sink;
    {
      std::scoped_lock lock(mutex_);
      if (active_rec_id_ == rec_id) {
        sink = active_rec_sink_;
      }
    }
    if (sink) {
      sink->OnResult(std::move(result));
    }
  }

  void OnRecognitionEnded(
      std::int64_t rec_id, bool stopped_by_caller, jint error_code, std::string message, jint native_code) {
    std::shared_ptr<PlatformRecognitionSink> sink;
    {
      std::scoped_lock lock(mutex_);
      if (active_rec_id_ == rec_id) {
        active_rec_id_ = 0;
        sink = std::exchange(active_rec_sink_, nullptr);
      }
    }
    if (!sink) {
      return;
    }
    if (error_code == 0) {
      sink->OnEnded(RecognitionEnded{
          stopped_by_caller ? RecognitionEndReason::StoppedByCaller : RecognitionEndReason::Completed,
          std::nullopt});
    } else {
      sink->OnEnded(RecognitionEnded{
          RecognitionEndReason::Failed,
          SpeechError{DecodeErrorCode(error_code), std::move(message), std::to_string(native_code)}});
    }
  }

  void OnTtsCapabilities(
      std::int64_t request_id, bool available, bool supports_word_progress, std::string default_voice_id) {
    std::optional<CallbackCompletion<SpeechResult<SynthesisCapabilities>>> completion;
    {
      std::scoped_lock lock(mutex_);
      if (const auto it = pending_tts_caps_.find(request_id); it != pending_tts_caps_.end()) {
        completion = it->second;
        pending_tts_caps_.erase(it);
      }
    }
    if (completion) {
      SynthesisCapabilities caps;
      caps.available = available;
      caps.supports_pause = false;
      caps.supports_word_progress = available && supports_word_progress;
      caps.supports_pitch = available;
      caps.supports_rate = available;
      caps.default_voice_id = std::move(default_voice_id);
      completion->Complete(SpeechResult<SynthesisCapabilities>::Success(std::move(caps)));
    }
  }

  void OnTtsVoices(std::int64_t request_id, std::vector<VoiceInfo> voices) {
    std::optional<PendingVoiceList> req;
    {
      std::scoped_lock lock(mutex_);
      if (const auto it = pending_voice_lists_.find(request_id); it != pending_voice_lists_.end()) {
        req = std::move(it->second);
        pending_voice_lists_.erase(it);
      }
    }
    if (!req) {
      return;
    }
    std::vector<VoiceInfo> filtered;
    for (auto& v : voices) {
      if (req->filter && !req->filter->empty() && !LocaleMatchesFilter(v.locale, *req->filter)) {
        continue;
      }
      filtered.push_back(std::move(v));
    }
    req->completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(filtered)));
  }

  void OnTtsStartResult(std::uint64_t utterance_id, jint error_code, std::string message) {
    std::function<void(SpeechResult<void>)> cb;
    {
      std::scoped_lock lock(mutex_);
      if (const auto it = pending_tts_starts_.find(utterance_id); it != pending_tts_starts_.end()) {
        cb = std::move(it->second);
        pending_tts_starts_.erase(it);
      }
    }
    if (!cb) {
      return;
    }
    if (error_code == 0) {
      cb(SpeechResult<void>::Success());
    } else {
      cb(SpeechResult<void>::Failure(SpeechError{DecodeErrorCode(error_code), std::move(message)}));
    }
  }

  void OnTtsStart(std::uint64_t utterance_id) {
    std::shared_ptr<PlatformUtteranceSink> sink;
    {
      std::scoped_lock lock(mutex_);
      if (active_tts_id_ && active_tts_id_->value == utterance_id) {
        sink = active_tts_sink_;
      }
    }
    if (sink) {
      sink->OnStart(UtteranceId{utterance_id});
    }
  }

  void OnTtsProgress(std::uint64_t utterance_id, jint utf16_offset, jint utf16_len) {
    std::shared_ptr<PlatformUtteranceSink> sink;
    std::pair<std::size_t, std::size_t> range{0, 0};
    {
      std::scoped_lock lock(mutex_);
      if (!active_tts_id_ || active_tts_id_->value != utterance_id) {
        return;
      }
      sink = active_tts_sink_;
      range = Utf16RangeToUtf8(
          active_tts_text_,
          static_cast<std::size_t>(std::max<jint>(0, utf16_offset)),
          static_cast<std::size_t>(std::max<jint>(0, utf16_len)));
    }
    if (sink) {
      sink->OnProgress(SpeechProgress{UtteranceId{utterance_id}, range.first, range.second, std::nullopt});
    }
  }

  void OnTtsFinish(std::uint64_t utterance_id, jint end_reason, jint error_code, std::string message) {
    std::shared_ptr<PlatformUtteranceSink> sink;
    {
      std::scoped_lock lock(mutex_);
      if (active_tts_id_ && active_tts_id_->value == utterance_id) {
        active_tts_id_.reset();
        active_tts_text_.clear();
        sink = std::exchange(active_tts_sink_, nullptr);
      }
    }
    if (!sink) {
      return;
    }
    UtteranceEndReason reason = UtteranceEndReason::Completed;
    if (end_reason == 1) reason = UtteranceEndReason::Interrupted;
    else if (end_reason == 2) reason = UtteranceEndReason::Cancelled;
    else if (end_reason == 3) reason = UtteranceEndReason::Failed;

    std::optional<SpeechError> err;
    if (reason == UtteranceEndReason::Failed) {
      err = SpeechError{DecodeErrorCode(error_code), std::move(message)};
    }
    sink->OnFinish(UtteranceOutcome{UtteranceId{utterance_id}, reason, std::move(err)});
  }

private:
  static void RegisterNativeCallbacks(JNIEnv* env, jclass bridge_cls);

  struct PendingRecCaps {
    RecognitionCapabilities caps;
    CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion;
  };
  struct PendingLocaleQuery {
    std::string locale;
    CallbackCompletion<SpeechResult<LocaleInfo>> completion;
  };
  struct PendingRecStart {
    std::int64_t rec_id;
    std::shared_ptr<PlatformRecognitionSink> sink;
    CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion;
  };
  struct PendingVoiceList {
    std::optional<std::string> filter;
    CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion;
  };

  JavaVM* vm_ = nullptr;
  jobject bridge_ = nullptr;
  std::int64_t handle_id_ = 0;
  std::atomic<std::int64_t> next_request_id_{1};

  jmethodID has_mic_perm_ = nullptr;
  jmethodID is_rec_avail_ = nullptr;
  jmethodID is_on_device_ = nullptr;
  jmethodID get_default_locale_ = nullptr;
  jmethodID query_rec_locales_ = nullptr;
  jmethodID start_rec_ = nullptr;
  jmethodID finish_rec_ = nullptr;
  jmethodID cancel_rec_ = nullptr;
  jmethodID query_tts_caps_ = nullptr;
  jmethodID list_tts_voices_ = nullptr;
  jmethodID start_utterance_ = nullptr;
  jmethodID stop_tts_ = nullptr;
  jmethodID shutdown_method_ = nullptr;

  std::mutex mutex_;
  std::map<std::int64_t, PendingRecCaps> pending_rec_caps_;
  std::map<std::int64_t, PendingLocaleQuery> pending_locale_queries_;
  std::optional<PendingRecStart> pending_rec_start_;
  std::int64_t active_rec_id_ = 0;
  std::shared_ptr<PlatformRecognitionSink> active_rec_sink_;

  std::map<std::int64_t, CallbackCompletion<SpeechResult<SynthesisCapabilities>>> pending_tts_caps_;
  std::map<std::int64_t, PendingVoiceList> pending_voice_lists_;
  std::map<std::uint64_t, std::function<void(SpeechResult<void>)>> pending_tts_starts_;
  std::optional<UtteranceId> active_tts_id_;
  std::string active_tts_text_;
  std::shared_ptr<PlatformUtteranceSink> active_tts_sink_;
};

void AndroidRecognitionSession::Finish(CallbackCompletion<SpeechResult<void>> completion) {
  if (const auto backend = backend_.lock()) {
    backend->FinishRecognitionId(rec_id_, completion);
  } else {
    completion.Complete(SpeechResult<void>::Success());
  }
}

void AndroidRecognitionSession::Cancel() noexcept {
  if (closed_.exchange(true)) {
    return;
  }
  if (const auto backend = backend_.lock()) {
    backend->CancelRecognitionId(rec_id_);
  }
}

void JNICALL NativeOnRecognitionLocales(
    JNIEnv* env, jclass, jlong handle, jlong req_id, jobjectArray ids, jbooleanArray on_device) {
  const auto backend = LookupBackend(handle);
  if (!backend) {
    return;
  }
  std::vector<LocaleInfo> locales;
  const jsize count = ids ? env->GetArrayLength(ids) : 0;
  jboolean* flags = (on_device && count > 0) ? env->GetBooleanArrayElements(on_device, nullptr) : nullptr;
  locales.reserve(static_cast<std::size_t>(count));
  for (jsize i = 0; i < count; ++i) {
    const android::LocalRef<jstring> s(env, static_cast<jstring>(env->GetObjectArrayElement(ids, i)));
    locales.push_back(LocaleInfo{FromJString(env, s.Get()), {}, flags ? (flags[i] == JNI_TRUE) : false});
  }
  if (flags) {
    env->ReleaseBooleanArrayElements(on_device, flags, JNI_ABORT);
  }
  backend->OnRecognitionLocales(req_id, std::move(locales));
}

void JNICALL NativeOnRecognitionStartResult(
    JNIEnv* env, jclass, jlong handle, jlong rec_id, jint err_code, jstring msg) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnRecognitionStartResult(rec_id, err_code, FromJString(env, msg));
  }
}

void JNICALL NativeOnRecognitionListening(JNIEnv*, jclass, jlong handle, jlong rec_id) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnRecognitionListening(rec_id);
  }
}

void JNICALL NativeOnRecognitionAudioLevel(JNIEnv*, jclass, jlong handle, jlong rec_id, jfloat level) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnRecognitionAudioLevel(rec_id, level);
  }
}

void JNICALL NativeOnRecognitionResult(
    JNIEnv* env, jclass, jlong handle, jlong rec_id, jlong seg_id, jboolean is_final,
    jobjectArray texts, jfloatArray scores) {
  const auto backend = LookupBackend(handle);
  if (!backend || !texts) {
    return;
  }
  const jsize count = env->GetArrayLength(texts);
  if (count <= 0) {
    return;
  }
  const jsize score_count = scores ? env->GetArrayLength(scores) : 0;
  jfloat* score_elems = (scores && score_count > 0) ? env->GetFloatArrayElements(scores, nullptr) : nullptr;

  RecognitionResult res;
  res.segment_id = static_cast<std::uint64_t>(seg_id);
  res.is_final = (is_final == JNI_TRUE);
  {
    const android::LocalRef<jstring> best(env, static_cast<jstring>(env->GetObjectArrayElement(texts, 0)));
    res.text = FromJString(env, best.Get());
    if (score_elems && score_count > 0 && score_elems[0] >= 0.0F) {
      res.confidence = score_elems[0];
    }
  }
  for (jsize i = 1; i < count; ++i) {
    const android::LocalRef<jstring> alt(env, static_cast<jstring>(env->GetObjectArrayElement(texts, i)));
    std::optional<float> conf;
    if (score_elems && i < score_count && score_elems[i] >= 0.0F) {
      conf = score_elems[i];
    }
    res.alternatives.push_back(RecognitionAlternative{FromJString(env, alt.Get()), conf});
  }
  if (score_elems) {
    env->ReleaseFloatArrayElements(scores, score_elems, JNI_ABORT);
  }
  backend->OnRecognitionResult(rec_id, std::move(res));
}

void JNICALL NativeOnRecognitionEnded(
    JNIEnv* env, jclass, jlong handle, jlong rec_id, jboolean stopped_by_caller,
    jint err_code, jstring msg, jint native_code) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnRecognitionEnded(
        rec_id, stopped_by_caller == JNI_TRUE, err_code, FromJString(env, msg), native_code);
  }
}

void JNICALL NativeOnTtsCapabilities(
    JNIEnv* env, jclass, jlong handle, jlong req_id, jboolean available,
    jboolean word_progress, jstring def_voice) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnTtsCapabilities(
        req_id, available == JNI_TRUE, word_progress == JNI_TRUE, FromJString(env, def_voice));
  }
}

void JNICALL NativeOnTtsVoices(
    JNIEnv* env, jclass, jlong handle, jlong req_id, jobjectArray ids, jobjectArray locales,
    jintArray qualities, jbooleanArray defaults, jbooleanArray networks) {
  const auto backend = LookupBackend(handle);
  if (!backend) {
    return;
  }
  const jsize n = ids ? env->GetArrayLength(ids) : 0;
  jint* q = (qualities && n > 0) ? env->GetIntArrayElements(qualities, nullptr) : nullptr;
  jboolean* d = (defaults && n > 0) ? env->GetBooleanArrayElements(defaults, nullptr) : nullptr;
  jboolean* net = (networks && n > 0) ? env->GetBooleanArrayElements(networks, nullptr) : nullptr;

  std::vector<VoiceInfo> voices;
  voices.reserve(static_cast<std::size_t>(n));
  for (jsize i = 0; i < n; ++i) {
    const android::LocalRef<jstring> id_s(env, static_cast<jstring>(env->GetObjectArrayElement(ids, i)));
    const android::LocalRef<jstring> loc_s(env, static_cast<jstring>(env->GetObjectArrayElement(locales, i)));
    VoiceInfo info;
    info.id = FromJString(env, id_s.Get());
    info.name = info.id;
    info.locale = FromJString(env, loc_s.Get());
    info.quality = q ? MapAndroidVoiceQuality(q[i]) : VoiceQuality::Default;
    info.is_default = d ? (d[i] == JNI_TRUE) : false;
    info.requires_network = net ? (net[i] == JNI_TRUE) : false;
    voices.push_back(std::move(info));
  }
  if (q) env->ReleaseIntArrayElements(qualities, q, JNI_ABORT);
  if (d) env->ReleaseBooleanArrayElements(defaults, d, JNI_ABORT);
  if (net) env->ReleaseBooleanArrayElements(networks, net, JNI_ABORT);
  backend->OnTtsVoices(req_id, std::move(voices));
}

void JNICALL NativeOnTtsStartResult(
    JNIEnv* env, jclass, jlong handle, jlong uid, jint err_code, jstring msg) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnTtsStartResult(static_cast<std::uint64_t>(uid), err_code, FromJString(env, msg));
  }
}

void JNICALL NativeOnTtsStart(JNIEnv*, jclass, jlong handle, jlong uid) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnTtsStart(static_cast<std::uint64_t>(uid));
  }
}

void JNICALL NativeOnTtsProgress(JNIEnv*, jclass, jlong handle, jlong uid, jint offset, jint len) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnTtsProgress(static_cast<std::uint64_t>(uid), offset, len);
  }
}

void JNICALL NativeOnTtsFinish(
    JNIEnv* env, jclass, jlong handle, jlong uid, jint end_reason, jint err_code, jstring msg) {
  if (const auto backend = LookupBackend(handle)) {
    backend->OnTtsFinish(static_cast<std::uint64_t>(uid), end_reason, err_code, FromJString(env, msg));
  }
}

void AndroidSpeechBackend::RegisterNativeCallbacks(JNIEnv* env, jclass bridge_cls) {
  static const JNINativeMethod methods[] = {
      {"nativeOnRecognitionLocales", "(JJ[Ljava/lang/String;[Z)V",
       reinterpret_cast<void*>(&NativeOnRecognitionLocales)},
      {"nativeOnRecognitionStartResult", "(JJILjava/lang/String;)V",
       reinterpret_cast<void*>(&NativeOnRecognitionStartResult)},
      {"nativeOnRecognitionListening", "(JJ)V",
       reinterpret_cast<void*>(&NativeOnRecognitionListening)},
      {"nativeOnRecognitionAudioLevel", "(JJF)V",
       reinterpret_cast<void*>(&NativeOnRecognitionAudioLevel)},
      {"nativeOnRecognitionResult", "(JJJZ[Ljava/lang/String;[F)V",
       reinterpret_cast<void*>(&NativeOnRecognitionResult)},
      {"nativeOnRecognitionEnded", "(JJZILjava/lang/String;I)V",
       reinterpret_cast<void*>(&NativeOnRecognitionEnded)},
      {"nativeOnTtsCapabilities", "(JJZZLjava/lang/String;)V",
       reinterpret_cast<void*>(&NativeOnTtsCapabilities)},
      {"nativeOnTtsVoices", "(JJ[Ljava/lang/String;[Ljava/lang/String;[I[Z[Z)V",
       reinterpret_cast<void*>(&NativeOnTtsVoices)},
      {"nativeOnTtsStartResult", "(JJILjava/lang/String;)V",
       reinterpret_cast<void*>(&NativeOnTtsStartResult)},
      {"nativeOnTtsStart", "(JJ)V", reinterpret_cast<void*>(&NativeOnTtsStart)},
      {"nativeOnTtsProgress", "(JJII)V", reinterpret_cast<void*>(&NativeOnTtsProgress)},
      {"nativeOnTtsFinish", "(JJIILjava/lang/String;)V",
       reinterpret_cast<void*>(&NativeOnTtsFinish)},
  };
  static std::mutex reg_mutex;
  static bool registered = false;
  std::scoped_lock lock(reg_mutex);
  if (!registered) {
    env->RegisterNatives(bridge_cls, methods, static_cast<jint>(sizeof(methods) / sizeof(methods[0])));
    CheckJni(env);
    registered = true;
  }
}

} // namespace

std::shared_ptr<PlatformSpeechBackend> CreatePlatformSpeechBackend(Runtime& runtime) {
  auto backend = std::make_shared<AndroidSpeechBackend>(android::GetPlatformEnv(runtime));
  backend->RegisterInGlobalTable();
  return backend;
}

} // namespace huxerui::speech::detail
