#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <Speech/Speech.h>

#include "platform_speech.h"
#include "speech_utf.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace huxerui::speech::detail {
namespace {

std::string FromNSString(NSString* value) {
  if (!value) {
    return {};
  }
  const char* utf8 = [value UTF8String];
  return utf8 ? std::string(utf8) : std::string();
}

NSString* ToNSString(const std::string& value) {
  return [[NSString alloc] initWithBytes:value.data()
                                  length:value.size()
                                encoding:NSUTF8StringEncoding];
}

std::string NormalizeBcp47Display(NSString* identifier) {
  std::string out = FromNSString(identifier);
  for (char& ch : out) {
    if (ch == '_') {
      ch = '-';
    }
  }
  return out;
}

bool HasPlistString(NSString* key) {
  id value = [[NSBundle mainBundle] objectForInfoDictionaryKey:key];
  return [value isKindOfClass:[NSString class]] && [static_cast<NSString*>(value) length] > 0;
}

SpeechAccess QueryIosMicrophoneAccess() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  switch ([[AVAudioSession sharedInstance] recordPermission]) {
    case AVAudioSessionRecordPermissionUndetermined: return SpeechAccess::NotDetermined;
    case AVAudioSessionRecordPermissionGranted: return SpeechAccess::Granted;
    case AVAudioSessionRecordPermissionDenied: return SpeechAccess::Denied;
  }
#pragma clang diagnostic pop
  return SpeechAccess::Unknown;
}

SpeechAccess MapIosSpeechAccess(SFSpeechRecognizerAuthorizationStatus status) {
  switch (status) {
    case SFSpeechRecognizerAuthorizationStatusNotDetermined: return SpeechAccess::NotDetermined;
    case SFSpeechRecognizerAuthorizationStatusAuthorized: return SpeechAccess::Granted;
    case SFSpeechRecognizerAuthorizationStatusDenied: return SpeechAccess::Denied;
    case SFSpeechRecognizerAuthorizationStatusRestricted: return SpeechAccess::Restricted;
  }
  return SpeechAccess::Unknown;
}

SpeechError MapIosRecognitionError(NSError* error) {
  if (!error) {
    return SpeechError{SpeechErrorCode::Failed, "iOS speech recognition failed"};
  }
  const std::string message = FromNSString(error.localizedDescription);
  const std::string code_str = FromNSString(error.domain) + ":" + std::to_string(error.code);

  if ([error.domain isEqualToString:@"kAFAssistantErrorDomain"]) {
    switch (error.code) {
      case 1110:
        return SpeechError{SpeechErrorCode::NoSpeech, message, code_str};
      case 203:
        return SpeechError{SpeechErrorCode::NoMatch, message, code_str};
      case 216:
      case 301:
        return SpeechError{SpeechErrorCode::Interrupted, message, code_str};
      case 1700:
        return SpeechError{SpeechErrorCode::PermissionDenied, message, code_str};
      default:
        break;
    }
  }
  if ([error.domain isEqualToString:NSURLErrorDomain]) {
    return SpeechError{SpeechErrorCode::NetworkFailed, message, code_str};
  }
  return SpeechError{SpeechErrorCode::Failed, message, code_str};
}

class IosRecognitionSession final
    : public PlatformRecognitionSession,
      public std::enable_shared_from_this<IosRecognitionSession> {
public:
  IosRecognitionSession(
      RecognitionOptions options,
      std::shared_ptr<PlatformRecognitionSink> sink)
      : options_(std::move(options)), sink_(std::move(sink)) {}

  ~IosRecognitionSession() override {
    Cancel();
  }

  SpeechResult<void> Start() {
    @autoreleasepool {
      if (!HasPlistString(@"NSMicrophoneUsageDescription") ||
          !HasPlistString(@"NSSpeechRecognitionUsageDescription")) {
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::ConfigurationMissing,
            "Info.plist must declare NSMicrophoneUsageDescription and NSSpeechRecognitionUsageDescription"});
      }

      const auto mic = QueryIosMicrophoneAccess();
      const auto speech = MapIosSpeechAccess([SFSpeechRecognizer authorizationStatus]);
      if (mic == SpeechAccess::NotDetermined || speech == SpeechAccess::NotDetermined) {
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::PermissionRequired,
            "Microphone and speech recognition permissions must be requested before starting"});
      }
      if (mic != SpeechAccess::Granted || speech != SpeechAccess::Granted) {
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::PermissionDenied,
            "Microphone or speech recognition permission was denied or restricted"});
      }

      SFSpeechRecognizer* recognizer = nil;
      if (options_.locale && !options_.locale->empty()) {
        NSLocale* locale = [NSLocale localeWithLocaleIdentifier:ToNSString(*options_.locale)];
        recognizer = [[SFSpeechRecognizer alloc] initWithLocale:locale];
      } else {
        recognizer = [[SFSpeechRecognizer alloc] init];
      }
      if (!recognizer) {
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Unavailable,
            "Requested recognition locale is not supported on this iOS device"});
      }
      if (!recognizer.isAvailable) {
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Unavailable,
            "iOS speech recognition service is currently unavailable"});
      }
      if (options_.offline == OfflinePolicy::RequireOnDevice && !recognizer.supportsOnDeviceRecognition) {
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::NetworkRequired,
            "On-device offline recognition is not available for the selected locale"});
      }

      AVAudioSession* audio_session = [AVAudioSession sharedInstance];
      NSError* session_error = nil;
      const AVAudioSessionCategoryOptions session_options =
          AVAudioSessionCategoryOptionDuckOthers |
          AVAudioSessionCategoryOptionDefaultToSpeaker |
          AVAudioSessionCategoryOptionAllowBluetooth;
      if (![audio_session setCategory:AVAudioSessionCategoryPlayAndRecord
                                 mode:AVAudioSessionModeMeasurement
                              options:session_options
                                error:&session_error] ||
          ![audio_session setActive:YES
                        withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                              error:&session_error]) {
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Busy,
            session_error ? FromNSString(session_error.localizedDescription)
                          : "Could not activate iOS AVAudioSession for recognition"});
      }

      SFSpeechAudioBufferRecognitionRequest* request = [[SFSpeechAudioBufferRecognitionRequest alloc] init];
      request.shouldReportPartialResults = options_.interim_results ? YES : NO;
      if (options_.offline == OfflinePolicy::RequireOnDevice) {
        request.requiresOnDeviceRecognition = YES;
      }
      if (@available(iOS 16.0, *)) {
        request.addsPunctuation = options_.auto_punctuation ? YES : NO;
      }
      if (!options_.contextual_phrases.empty()) {
        NSMutableArray<NSString*>* phrases =
            [NSMutableArray arrayWithCapacity:options_.contextual_phrases.size()];
        for (const auto& phrase : options_.contextual_phrases) {
          if (NSString* str = ToNSString(phrase)) {
            [phrases addObject:str];
          }
        }
        request.contextualStrings = phrases;
      }

      AVAudioEngine* engine = [[AVAudioEngine alloc] init];
      AVAudioInputNode* input_node = engine.inputNode;
      AVAudioFormat* format = [input_node outputFormatForBus:0];
      if (!format || format.channelCount == 0 || format.sampleRate <= 0.0) {
        [audio_session setActive:NO
                     withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                           error:nil];
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Unavailable, "iOS microphone input format is unavailable"});
      }

      std::weak_ptr<IosRecognitionSession> weak = weak_from_this();
      id interruption_observer = [[NSNotificationCenter defaultCenter]
          addObserverForName:AVAudioSessionInterruptionNotification
                      object:audio_session
                       queue:nil
                  usingBlock:^(NSNotification* note) {
                    NSNumber* type_num = note.userInfo[AVAudioSessionInterruptionTypeKey];
                    if (type_num &&
                        type_num.unsignedIntegerValue == AVAudioSessionInterruptionTypeBegan) {
                      if (const auto self = weak.lock()) {
                        self->CompleteEnd(
                            RecognitionEndReason::Interrupted,
                            SpeechError{SpeechErrorCode::Interrupted,
                                        "iOS audio session was interrupted"});
                      }
                    }
                  }];

      {
        std::scoped_lock lock(mutex_);
        recognizer_ = recognizer;
        request_ = request;
        engine_ = engine;
        interruption_observer_ = interruption_observer;
        audio_session_active_ = true;
        last_level_time_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(100);
      }

      const bool monitor_level = options_.monitor_audio_level;
      [input_node installTapOnBus:0
                       bufferSize:1024
                           format:format
                            block:^(AVAudioPCMBuffer* buffer, AVAudioTime*) {
                              const auto self = weak.lock();
                              if (!self) {
                                return;
                              }
                              SFSpeechAudioBufferRecognitionRequest* active_req = nil;
                              {
                                std::scoped_lock lock(self->mutex_);
                                if (self->finished_ || self->audio_stopped_) {
                                  return;
                                }
                                active_req = self->request_;
                              }
                              if (active_req && buffer) {
                                [active_req appendAudioPCMBuffer:buffer];
                              }
                              if (monitor_level && buffer && buffer.floatChannelData &&
                                  buffer.frameLength > 0) {
                                const auto now = std::chrono::steady_clock::now();
                                bool should_emit = false;
                                {
                                  std::scoped_lock lock(self->mutex_);
                                  if (now - self->last_level_time_ >= std::chrono::milliseconds(50)) {
                                    self->last_level_time_ = now;
                                    should_emit = true;
                                  }
                                }
                                if (should_emit) {
                                  const float* samples = buffer.floatChannelData[0];
                                  const AVAudioFrameCount count = buffer.frameLength;
                                  double sum_sq = 0.0;
                                  for (AVAudioFrameCount i = 0; i < count; ++i) {
                                    const double s = static_cast<double>(samples[i]);
                                    sum_sq += s * s;
                                  }
                                  const float rms = static_cast<float>(std::sqrt(sum_sq / count));
                                  self->sink_->OnAudioLevel(std::clamp(rms * 3.0F, 0.0F, 1.0F));
                                }
                              }
                            }];

      NSError* start_error = nil;
      [engine prepare];
      if (![engine startAndReturnError:&start_error]) {
        [input_node removeTapOnBus:0];
        TeardownAudioSession();
        return SpeechResult<void>::Failure(SpeechError{
            SpeechErrorCode::Failed,
            start_error ? FromNSString(start_error.localizedDescription)
                        : "Failed to start iOS AVAudioEngine"});
      }

      SFSpeechRecognitionTask* task = [recognizer
          recognitionTaskWithRequest:request
                       resultHandler:^(SFSpeechRecognitionResult* result, NSError* error) {
                         const auto self = weak.lock();
                         if (!self) {
                           return;
                         }
                         self->HandleResult(result, error);
                       }];

      {
        std::scoped_lock lock(mutex_);
        task_ = task;
      }

      sink_->OnStateChanged(RecognitionState::Listening);
      return SpeechResult<void>::Success();
    }
  }

  void Finish(CallbackCompletion<SpeechResult<void>> completion) override {
    @autoreleasepool {
      SFSpeechAudioBufferRecognitionRequest* request = nil;
      AVAudioEngine* engine = nil;
      bool already_finished = false;
      {
        std::scoped_lock lock(mutex_);
        already_finished = finished_;
        finishing_ = true;
        audio_stopped_ = true;
        request = request_;
        engine = engine_;
        if (!already_finished) {
          finish_completion_ = completion;
        }
      }
      if (already_finished) {
        completion.Complete(SpeechResult<void>::Success());
        return;
      }
      if (engine) {
        [engine.inputNode removeTapOnBus:0];
        [engine stop];
      }
      if (request) {
        [request endAudio];
      }
    }
  }

  void Cancel() noexcept override {
    @autoreleasepool {
      AVAudioEngine* engine = nil;
      SFSpeechAudioBufferRecognitionRequest* request = nil;
      SFSpeechRecognitionTask* task = nil;
      std::optional<CallbackCompletion<SpeechResult<void>>> finish_completion;
      {
        std::scoped_lock lock(mutex_);
        if (finished_) {
          return;
        }
        finished_ = true;
        audio_stopped_ = true;
        engine = engine_;
        request = request_;
        task = task_;
        engine_ = nil;
        request_ = nil;
        task_ = nil;
        recognizer_ = nil;
        finish_completion = std::exchange(finish_completion_, std::nullopt);
      }
      if (engine) {
        [engine.inputNode removeTapOnBus:0];
        [engine stop];
      }
      if (request) {
        [request endAudio];
      }
      if (task) {
        [task cancel];
      }
      TeardownAudioSession();
      if (finish_completion) {
        finish_completion->Complete(SpeechResult<void>::Success());
      }
    }
  }

private:
  void TeardownAudioSession() noexcept {
    id observer = nil;
    bool was_active = false;
    {
      std::scoped_lock lock(mutex_);
      observer = interruption_observer_;
      interruption_observer_ = nil;
      was_active = audio_session_active_;
      audio_session_active_ = false;
    }
    if (observer) {
      [[NSNotificationCenter defaultCenter] removeObserver:observer];
    }
    if (was_active) {
      [[AVAudioSession sharedInstance]
            setActive:NO
          withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                error:nil];
    }
  }

  void HandleResult(SFSpeechRecognitionResult* result, NSError* error) {
    @autoreleasepool {
      if (result) {
        SFTranscription* best = result.bestTranscription;
        RecognitionResult out;
        out.segment_id = segment_id_;
        out.is_final = result.isFinal ? true : false;
        out.text = FromNSString(best.formattedString);

        if (best.segments.count > 0) {
          float sum_conf = 0.0F;
          std::size_t conf_count = 0;
          out.timings.reserve(best.segments.count);
          for (SFTranscriptionSegment* seg in best.segments) {
            const auto [utf8_off, utf8_len] = Utf16RangeToUtf8(
                out.text, seg.substringRange.location, seg.substringRange.length);
            RecognitionWordTiming timing;
            timing.utf8_offset = utf8_off;
            timing.utf8_length = utf8_len;
            timing.timestamp = std::chrono::milliseconds(
                static_cast<std::int64_t>(std::llround(seg.timestamp * 1000.0)));
            timing.duration = std::chrono::milliseconds(
                static_cast<std::int64_t>(std::llround(seg.duration * 1000.0)));
            if (seg.confidence > 0.0F) {
              timing.confidence = seg.confidence;
              sum_conf += seg.confidence;
              ++conf_count;
            }
            out.timings.push_back(std::move(timing));
          }
          if (conf_count > 0) {
            out.confidence = sum_conf / static_cast<float>(conf_count);
          }
        }

        if (options_.max_alternatives > 1 && result.transcriptions.count > 1) {
          const NSUInteger limit = std::min<NSUInteger>(
              result.transcriptions.count, static_cast<NSUInteger>(options_.max_alternatives));
          for (NSUInteger i = 1; i < limit; ++i) {
            SFTranscription* alt = result.transcriptions[i];
            out.alternatives.push_back(RecognitionAlternative{
                FromNSString(alt.formattedString), std::nullopt});
          }
        }

        const bool is_final = out.is_final;
        sink_->OnResult(std::move(out));
        if (is_final) {
          ++segment_id_;
          CompleteEnd(
              finishing_ ? RecognitionEndReason::StoppedByCaller : RecognitionEndReason::Completed,
              std::nullopt);
          return;
        }
      }

      if (error) {
        const auto mapped = MapIosRecognitionError(error);
        const bool was_finishing = [&] {
          std::scoped_lock lock(mutex_);
          return finishing_;
        }();
        if (was_finishing &&
            (mapped.code == SpeechErrorCode::Interrupted || mapped.code == SpeechErrorCode::NoSpeech)) {
          CompleteEnd(RecognitionEndReason::StoppedByCaller, std::nullopt);
        } else {
          CompleteEnd(RecognitionEndReason::Failed, mapped);
        }
      }
    }
  }

  void CompleteEnd(RecognitionEndReason reason, std::optional<SpeechError> error) {
    AVAudioEngine* engine = nil;
    SFSpeechRecognitionTask* task = nil;
    std::optional<CallbackCompletion<SpeechResult<void>>> finish_completion;
    {
      std::scoped_lock lock(mutex_);
      if (finished_) {
        return;
      }
      finished_ = true;
      audio_stopped_ = true;
      engine = engine_;
      task = task_;
      engine_ = nil;
      request_ = nil;
      task_ = nil;
      recognizer_ = nil;
      finish_completion = std::exchange(finish_completion_, std::nullopt);
    }
    if (engine) {
      [engine.inputNode removeTapOnBus:0];
      [engine stop];
    }
    if (reason == RecognitionEndReason::Interrupted && task) {
      [task cancel];
    }
    TeardownAudioSession();
    if (finish_completion) {
      finish_completion->Complete(SpeechResult<void>::Success());
    }
    sink_->OnEnded(RecognitionEnded{reason, std::move(error)});
  }

  RecognitionOptions options_;
  std::shared_ptr<PlatformRecognitionSink> sink_;
  std::mutex mutex_;
  SFSpeechRecognizer* recognizer_ = nil;
  SFSpeechAudioBufferRecognitionRequest* request_ = nil;
  SFSpeechRecognitionTask* task_ = nil;
  AVAudioEngine* engine_ = nil;
  id interruption_observer_ = nil;
  bool audio_session_active_ = false;
  std::chrono::steady_clock::time_point last_level_time_;
  std::uint64_t segment_id_ = 1;
  bool audio_stopped_ = false;
  bool finishing_ = false;
  bool finished_ = false;
  std::optional<CallbackCompletion<SpeechResult<void>>> finish_completion_;
};

struct IosActiveUtterance {
  UtteranceId id;
  std::string text;
  std::shared_ptr<PlatformUtteranceSink> sink;
};

} // namespace
} // namespace huxerui::speech::detail

@interface HuxerIosSpeechSynthDelegate : NSObject <AVSpeechSynthesizerDelegate>
- (void)setActiveId:(huxerui::speech::UtteranceId)utteranceId
               text:(std::string)text
               sink:(std::shared_ptr<huxerui::speech::detail::PlatformUtteranceSink>)sink;
- (void)clearActive;
@end

@implementation HuxerIosSpeechSynthDelegate {
  std::mutex _mutex;
  std::optional<huxerui::speech::detail::IosActiveUtterance> _active;
}

- (void)setActiveId:(huxerui::speech::UtteranceId)utteranceId
               text:(std::string)text
               sink:(std::shared_ptr<huxerui::speech::detail::PlatformUtteranceSink>)sink {
  std::scoped_lock lock(_mutex);
  _active = huxerui::speech::detail::IosActiveUtterance{utteranceId, std::move(text), std::move(sink)};
}

- (void)clearActive {
  std::scoped_lock lock(_mutex);
  _active.reset();
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer
    didStartSpeechUtterance:(AVSpeechUtterance*)utterance {
  huxerui::speech::UtteranceId uid;
  std::shared_ptr<huxerui::speech::detail::PlatformUtteranceSink> sink;
  {
    std::scoped_lock lock(_mutex);
    if (!_active) {
      return;
    }
    uid = _active->id;
    sink = _active->sink;
  }
  if (sink) {
    sink->OnStart(uid);
  }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer
    willSpeakRangeOfSpeechString:(NSRange)characterRange
                       utterance:(AVSpeechUtterance*)utterance {
  huxerui::speech::UtteranceId uid;
  std::shared_ptr<huxerui::speech::detail::PlatformUtteranceSink> sink;
  std::pair<std::size_t, std::size_t> range{0, 0};
  {
    std::scoped_lock lock(_mutex);
    if (!_active) {
      return;
    }
    uid = _active->id;
    sink = _active->sink;
    range = huxerui::speech::detail::Utf16RangeToUtf8(
        _active->text, characterRange.location, characterRange.length);
  }
  if (sink) {
    sink->OnProgress(huxerui::speech::SpeechProgress{uid, range.first, range.second, std::nullopt});
  }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer
    didPauseSpeechUtterance:(AVSpeechUtterance*)utterance {
  huxerui::speech::UtteranceId uid;
  std::shared_ptr<huxerui::speech::detail::PlatformUtteranceSink> sink;
  {
    std::scoped_lock lock(_mutex);
    if (!_active) {
      return;
    }
    uid = _active->id;
    sink = _active->sink;
  }
  if (sink) {
    sink->OnPause(uid);
  }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer
    didContinueSpeechUtterance:(AVSpeechUtterance*)utterance {
  huxerui::speech::UtteranceId uid;
  std::shared_ptr<huxerui::speech::detail::PlatformUtteranceSink> sink;
  {
    std::scoped_lock lock(_mutex);
    if (!_active) {
      return;
    }
    uid = _active->id;
    sink = _active->sink;
  }
  if (sink) {
    sink->OnResume(uid);
  }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer
    didFinishSpeechUtterance:(AVSpeechUtterance*)utterance {
  std::optional<huxerui::speech::detail::IosActiveUtterance> finished;
  {
    std::scoped_lock lock(_mutex);
    finished = std::exchange(_active, std::nullopt);
  }
  if (finished && finished->sink) {
    finished->sink->OnFinish(huxerui::speech::UtteranceOutcome{
        finished->id, huxerui::speech::UtteranceEndReason::Completed, std::nullopt});
  }
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer
    didCancelSpeechUtterance:(AVSpeechUtterance*)utterance {
  std::optional<huxerui::speech::detail::IosActiveUtterance> cancelled;
  {
    std::scoped_lock lock(_mutex);
    cancelled = std::exchange(_active, std::nullopt);
  }
  if (cancelled && cancelled->sink) {
    cancelled->sink->OnFinish(huxerui::speech::UtteranceOutcome{
        cancelled->id, huxerui::speech::UtteranceEndReason::Interrupted, std::nullopt});
  }
}

@end

namespace huxerui::speech::detail {
namespace {

class IosSpeechBackend final : public PlatformSpeechBackend {
public:
  IosSpeechBackend() {
    @autoreleasepool {
      synth_delegate_ = [[HuxerIosSpeechSynthDelegate alloc] init];
      synthesizer_ = [[AVSpeechSynthesizer alloc] init];
      synthesizer_.delegate = synth_delegate_;
    }
  }

  ~IosSpeechBackend() override {
    Shutdown();
  }

  void QueryRecognitionCapabilities(
      CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion) override {
    @autoreleasepool {
      RecognitionCapabilities caps;
      NSSet<NSLocale*>* supported = [SFSpeechRecognizer supportedLocales];
      caps.available = supported.count > 0;
      caps.supports_streaming_interim = caps.available;
      caps.supports_continuous = caps.available;
      caps.supports_audio_level = caps.available;
      caps.supports_contextual_phrases = caps.available;
      if (@available(iOS 16.0, *)) {
        caps.supports_auto_punctuation = caps.available;
      }
      caps.default_locale = NormalizeBcp47Display([NSLocale currentLocale].localeIdentifier);

      NSLocale* display_locale = [NSLocale currentLocale];
      caps.locales.reserve(supported.count);
      for (NSLocale* loc in supported) {
        SFSpeechRecognizer* rec = [[SFSpeechRecognizer alloc] initWithLocale:loc];
        const bool on_device = rec ? (rec.supportsOnDeviceRecognition ? true : false) : false;
        if (on_device) {
          caps.supports_on_device = true;
        }
        NSString* name = [display_locale localizedStringForLocaleIdentifier:loc.localeIdentifier];
        caps.locales.push_back(LocaleInfo{
            NormalizeBcp47Display(loc.localeIdentifier),
            FromNSString(name),
            on_device,
        });
      }
      std::sort(caps.locales.begin(), caps.locales.end(), [](const LocaleInfo& a, const LocaleInfo& b) {
        return a.id < b.id;
      });
      completion.Complete(SpeechResult<RecognitionCapabilities>::Success(std::move(caps)));
    }
  }

  void QueryLocale(
      std::string locale, CallbackCompletion<SpeechResult<LocaleInfo>> completion) override {
    @autoreleasepool {
      NSLocale* ns_locale = [NSLocale localeWithLocaleIdentifier:ToNSString(locale)];
      SFSpeechRecognizer* rec = [[SFSpeechRecognizer alloc] initWithLocale:ns_locale];
      if (!rec) {
        completion.Complete(SpeechResult<LocaleInfo>::Failure(SpeechError{
            SpeechErrorCode::Unavailable, "Locale is not supported by iOS Speech framework"}));
        return;
      }
      NSString* name = [[NSLocale currentLocale] localizedStringForLocaleIdentifier:ns_locale.localeIdentifier];
      completion.Complete(SpeechResult<LocaleInfo>::Success(LocaleInfo{
          NormalizeBcp47Display(ns_locale.localeIdentifier),
          FromNSString(name),
          rec.supportsOnDeviceRecognition ? true : false,
      }));
    }
  }

  void CheckRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    @autoreleasepool {
      RecognitionAccess access;
      access.microphone = QueryIosMicrophoneAccess();
      access.speech_recognition = MapIosSpeechAccess([SFSpeechRecognizer authorizationStatus]);
      completion.Complete(SpeechResult<RecognitionAccess>::Success(access));
    }
  }

  void RequestRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    @autoreleasepool {
      if (!HasPlistString(@"NSMicrophoneUsageDescription") ||
          !HasPlistString(@"NSSpeechRecognitionUsageDescription")) {
        completion.Complete(SpeechResult<RecognitionAccess>::Failure(SpeechError{
            SpeechErrorCode::ConfigurationMissing,
            "Info.plist must declare NSMicrophoneUsageDescription and NSSpeechRecognitionUsageDescription"}));
        return;
      }

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      [[AVAudioSession sharedInstance] requestRecordPermission:^(BOOL mic_granted) {
        const auto mic_access = mic_granted ? SpeechAccess::Granted : QueryIosMicrophoneAccess();
        [SFSpeechRecognizer requestAuthorization:^(SFSpeechRecognizerAuthorizationStatus speech_status) {
          RecognitionAccess access;
          access.microphone = mic_access;
          access.speech_recognition = MapIosSpeechAccess(speech_status);
          completion.Complete(SpeechResult<RecognitionAccess>::Success(access));
        }];
      }];
#pragma clang diagnostic pop
    }
  }

  void StartRecognition(
      RecognitionOptions options,
      std::shared_ptr<PlatformRecognitionSink> sink,
      CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) override {
    auto session = std::make_shared<IosRecognitionSession>(std::move(options), std::move(sink));
    auto started = session->Start();
    if (!started.Succeeded()) {
      completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
          std::move(started).Error()));
      return;
    }
    completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Success(
        std::move(session)));
  }

  void QuerySynthesisCapabilities(
      CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion) override {
    @autoreleasepool {
      SynthesisCapabilities caps;
      caps.available = true;
      caps.supports_pause = true;
      caps.supports_word_progress = true;
      caps.supports_pitch = true;
      caps.supports_rate = true;
      AVSpeechSynthesisVoice* default_voice =
          [AVSpeechSynthesisVoice voiceWithLanguage:[AVSpeechSynthesisVoice currentLanguageCode]];
      if (default_voice) {
        caps.default_voice_id = FromNSString(default_voice.identifier);
      }
      completion.Complete(SpeechResult<SynthesisCapabilities>::Success(std::move(caps)));
    }
  }

  void ListVoices(
      std::optional<std::string> locale_filter,
      CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) override {
    @autoreleasepool {
      NSArray<AVSpeechSynthesisVoice*>* voices = [AVSpeechSynthesisVoice speechVoices];
      AVSpeechSynthesisVoice* default_voice =
          [AVSpeechSynthesisVoice voiceWithLanguage:[AVSpeechSynthesisVoice currentLanguageCode]];
      const std::string default_id = default_voice ? FromNSString(default_voice.identifier) : std::string();

      std::vector<VoiceInfo> out;
      out.reserve(voices.count);
      for (AVSpeechSynthesisVoice* v in voices) {
        const std::string loc = NormalizeBcp47Display(v.language);
        if (locale_filter && !locale_filter->empty() && !LocaleMatchesFilter(loc, *locale_filter)) {
          continue;
        }
        VoiceInfo info;
        info.id = FromNSString(v.identifier);
        info.name = FromNSString(v.name);
        info.locale = loc;
        info.is_default = (!default_id.empty() && info.id == default_id);
        info.requires_network = false;
        if (v.quality == AVSpeechSynthesisVoiceQualityEnhanced) {
          info.quality = VoiceQuality::Enhanced;
        } else {
          info.quality = VoiceQuality::Default;
          if (@available(iOS 16.0, *)) {
            if (v.quality == AVSpeechSynthesisVoiceQualityPremium) {
              info.quality = VoiceQuality::Premium;
            }
          }
        }
        switch (v.gender) {
          case AVSpeechSynthesisVoiceGenderFemale: info.gender = VoiceGender::Female; break;
          case AVSpeechSynthesisVoiceGenderMale: info.gender = VoiceGender::Male; break;
          default: info.gender = VoiceGender::Unspecified; break;
        }
        out.push_back(std::move(info));
      }
      completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(out)));
    }
  }

  void StartUtterance(
      UtteranceId id,
      UtteranceRequest request,
      std::shared_ptr<PlatformUtteranceSink> sink,
      std::function<void(SpeechResult<void>)> on_started) override {
    @autoreleasepool {
      NSString* text = ToNSString(request.text);
      if (!text) {
        on_started(SpeechResult<void>::Failure(
            SpeechError{SpeechErrorCode::InvalidArgument, "Utterance text is not valid UTF-8"}));
        return;
      }

      AVSpeechSynthesisVoice* voice = nil;
      if (request.voice_id) {
        voice = [AVSpeechSynthesisVoice voiceWithIdentifier:ToNSString(*request.voice_id)];
        if (!voice) {
          on_started(SpeechResult<void>::Failure(
              SpeechError{SpeechErrorCode::InvalidArgument, "Requested voice_id was not found"}));
          return;
        }
      } else if (request.locale) {
        voice = [AVSpeechSynthesisVoice voiceWithLanguage:ToNSString(*request.locale)];
      }

      AVAudioSession* audio_session = [AVAudioSession sharedInstance];
      if (![audio_session.category isEqualToString:AVAudioSessionCategoryPlayAndRecord]) {
        [audio_session setCategory:AVAudioSessionCategoryPlayback
                              mode:AVAudioSessionModeSpokenAudio
                           options:AVAudioSessionCategoryOptionDuckOthers
                             error:nil];
        [audio_session setActive:YES error:nil];
      }

      AVSpeechUtterance* utterance = [AVSpeechUtterance speechUtteranceWithString:text];
      if (voice) {
        utterance.voice = voice;
      }
      utterance.rate = MapNormalizedRateToPiecewise(
          request.rate,
          AVSpeechUtteranceMinimumSpeechRate,
          AVSpeechUtteranceDefaultSpeechRate,
          AVSpeechUtteranceMaximumSpeechRate);
      utterance.pitchMultiplier = request.pitch;
      utterance.volume = request.volume;

      [synth_delegate_ setActiveId:id text:request.text sink:std::move(sink)];
      [synthesizer_ speakUtterance:utterance];
      on_started(SpeechResult<void>::Success());
    }
  }

  void PauseSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    @autoreleasepool {
      if (synthesizer_.isSpeaking && !synthesizer_.isPaused) {
        [synthesizer_ pauseSpeakingAtBoundary:AVSpeechBoundaryImmediate];
      }
      completion.Complete(SpeechResult<void>::Success());
    }
  }

  void ResumeSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    @autoreleasepool {
      if (synthesizer_.isPaused) {
        [synthesizer_ continueSpeaking];
      }
      completion.Complete(SpeechResult<void>::Success());
    }
  }

  void StopActiveUtterance() noexcept override {
    @autoreleasepool {
      [synth_delegate_ clearActive];
      if (synthesizer_.isSpeaking || synthesizer_.isPaused) {
        [synthesizer_ stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
      }
    }
  }

  void Shutdown() noexcept override {
    StopActiveUtterance();
    @autoreleasepool {
      synthesizer_.delegate = nil;
      synthesizer_ = nil;
      synth_delegate_ = nil;
    }
  }

private:
  AVSpeechSynthesizer* synthesizer_ = nil;
  HuxerIosSpeechSynthDelegate* synth_delegate_ = nil;
};

} // namespace

std::shared_ptr<PlatformSpeechBackend> CreatePlatformSpeechBackend(Runtime&) {
  return std::make_shared<IosSpeechBackend>();
}

} // namespace huxerui::speech::detail
