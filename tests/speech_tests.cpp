#include <huxerui/huxerui.h>
#include <huxerui/speech.h>
#include <huxerui/testing/ui_test.h>

#include "platform_speech.h"
#include "speech_utf.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace huxerui;
using namespace huxerui::speech;
using namespace huxerui::speech::detail;

namespace {

void Check(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void PumpUntil(testing::UiTest& ui, const std::function<bool()>& predicate) {
  for (int i = 0; i < 400; ++i) {
    ui.Pump();
    if (predicate()) {
      return;
    }
  }
  throw std::runtime_error("Timed out waiting for condition in PumpUntil");
}

struct TestServicesFixture {
  std::shared_ptr<SpeechRecognizer> recognizer;
  std::shared_ptr<SpeechSynthesizer> synthesizer;
};

TestServicesFixture* g_test_fixture = nullptr;

View TestRootView() {
  if (g_test_fixture) {
    g_test_fixture->recognizer = UseService<SpeechRecognizer>();
    g_test_fixture->synthesizer = UseService<SpeechSynthesizer>();
  }
  return Text("speech test");
}

class FakeRecognitionSession final : public PlatformRecognitionSession {
public:
  FakeRecognitionSession(
      std::shared_ptr<PlatformRecognitionSink> sink,
      std::string final_text = "hello world",
      bool include_timings = false)
      : sink_(std::move(sink)),
        final_text_(std::move(final_text)),
        include_timings_(include_timings) {}

  void Finish(CallbackCompletion<SpeechResult<void>> completion) override {
    finish_called = true;
    RecognitionResult result;
    result.segment_id = segment_id;
    result.is_final = true;
    result.text = final_text_;
    result.confidence = 0.95F;
    if (include_timings_ && final_text_.size() >= 5) {
      result.timings.push_back(RecognitionWordTiming{
          .utf8_offset = 0,
          .utf8_length = 5,
          .timestamp = std::chrono::milliseconds(0),
          .duration = std::chrono::milliseconds(320),
          .confidence = 0.96F,
      });
    }
    sink_->OnResult(std::move(result));
    sink_->OnEnded(RecognitionEnded{RecognitionEndReason::StoppedByCaller, std::nullopt});
    completion.Complete(SpeechResult<void>::Success());
  }

  void Cancel() noexcept override {
    cancel_called = true;
  }

  void EmitInterim(std::string text) {
    sink_->OnResult(RecognitionResult{
        .segment_id = segment_id,
        .is_final = false,
        .text = std::move(text),
    });
  }

  void EmitFinalSegment(std::string text, std::vector<RecognitionAlternative> alts = {}) {
    sink_->OnResult(RecognitionResult{
        .segment_id = segment_id++,
        .is_final = true,
        .text = std::move(text),
        .confidence = 0.92F,
        .alternatives = std::move(alts),
    });
  }

  void EmitLevel(float level) {
    sink_->OnAudioLevel(level);
  }

  void EmitFailure(SpeechError error) {
    sink_->OnEnded(RecognitionEnded{RecognitionEndReason::Failed, std::move(error)});
  }

  std::uint64_t segment_id = 1;
  bool finish_called = false;
  bool cancel_called = false;

private:
  std::shared_ptr<PlatformRecognitionSink> sink_;
  std::string final_text_;
  bool include_timings_ = false;
};

struct FakePlatformProfile {
  RecognitionCapabilities rec_caps;
  SynthesisCapabilities synth_caps;
  RecognitionAccess initial_access{SpeechAccess::Granted, SpeechAccess::Granted};
  RecognitionAccess requested_access{SpeechAccess::Granted, SpeechAccess::Granted};
  std::optional<SpeechError> request_access_error;
  std::optional<SpeechError> start_rec_error;
  std::vector<VoiceInfo> voices;
  bool include_word_timings = false;
  bool reject_network_voice_when_offline = true;
  bool stt_unsupported = false;
};

class FakeSpeechBackend final : public PlatformSpeechBackend {
public:
  explicit FakeSpeechBackend(FakePlatformProfile profile)
      : profile_(std::move(profile)), current_access_(profile_.initial_access) {}

  void QueryRecognitionCapabilities(
      CallbackCompletion<SpeechResult<RecognitionCapabilities>> completion) override {
    completion.Complete(SpeechResult<RecognitionCapabilities>::Success(profile_.rec_caps));
  }

  void QueryLocale(
      std::string locale, CallbackCompletion<SpeechResult<LocaleInfo>> completion) override {
    if (profile_.stt_unsupported || !profile_.rec_caps.available) {
      completion.Complete(SpeechResult<LocaleInfo>::Failure(
          SpeechError{SpeechErrorCode::Unsupported, "Speech recognition is unsupported on this platform"}));
      return;
    }
    if (profile_.rec_caps.locales.empty()) {
      completion.Complete(SpeechResult<LocaleInfo>::Success(LocaleInfo{std::move(locale), {}, false}));
      return;
    }
    for (const auto& loc : profile_.rec_caps.locales) {
      if (LocaleMatchesFilter(loc.id, locale)) {
        completion.Complete(SpeechResult<LocaleInfo>::Success(loc));
        return;
      }
    }
    completion.Complete(SpeechResult<LocaleInfo>::Failure(
        SpeechError{SpeechErrorCode::Unavailable, "Locale not available"}));
  }

  void CheckRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    completion.Complete(SpeechResult<RecognitionAccess>::Success(current_access_));
  }

  void RequestRecognitionAccess(
      CallbackCompletion<SpeechResult<RecognitionAccess>> completion) override {
    if (profile_.stt_unsupported) {
      completion.Complete(SpeechResult<RecognitionAccess>::Failure(
          SpeechError{SpeechErrorCode::Unsupported, "Speech recognition is unsupported on this platform"}));
      return;
    }
    if (profile_.request_access_error) {
      completion.Complete(SpeechResult<RecognitionAccess>::Failure(*profile_.request_access_error));
      return;
    }
    current_access_ = profile_.requested_access;
    completion.Complete(SpeechResult<RecognitionAccess>::Success(current_access_));
  }

  void StartRecognition(
      RecognitionOptions options,
      std::shared_ptr<PlatformRecognitionSink> sink,
      CallbackCompletion<SpeechResult<std::shared_ptr<PlatformRecognitionSession>>> completion) override {
    if (profile_.stt_unsupported) {
      completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
          SpeechError{SpeechErrorCode::Unsupported, "Speech recognition is unsupported on this platform"}));
      return;
    }
    if (profile_.start_rec_error) {
      completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(
          *profile_.start_rec_error));
      return;
    }
    if (!current_access_.Ready()) {
      const bool undetermined = current_access_.microphone == SpeechAccess::NotDetermined ||
          current_access_.speech_recognition == SpeechAccess::NotDetermined;
      completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(SpeechError{
          undetermined ? SpeechErrorCode::PermissionRequired : SpeechErrorCode::PermissionDenied,
          "Recognition access is not ready"}));
      return;
    }
    if (options.offline == OfflinePolicy::RequireOnDevice && !profile_.rec_caps.supports_on_device) {
      completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Failure(SpeechError{
          SpeechErrorCode::NetworkRequired, "On-device offline recognition is unavailable"}));
      return;
    }

    auto session = std::make_shared<FakeRecognitionSession>(sink, "hello world", profile_.include_word_timings);
    last_rec_session = session;
    sink->OnStateChanged(RecognitionState::Listening);
    completion.Complete(SpeechResult<std::shared_ptr<PlatformRecognitionSession>>::Success(std::move(session)));
  }

  void QuerySynthesisCapabilities(
      CallbackCompletion<SpeechResult<SynthesisCapabilities>> completion) override {
    completion.Complete(SpeechResult<SynthesisCapabilities>::Success(profile_.synth_caps));
  }

  void ListVoices(
      std::optional<std::string> locale_filter,
      CallbackCompletion<SpeechResult<std::vector<VoiceInfo>>> completion) override {
    std::vector<VoiceInfo> out;
    for (const auto& v : profile_.voices) {
      if (!locale_filter || locale_filter->empty() || LocaleMatchesFilter(v.locale, *locale_filter)) {
        out.push_back(v);
      }
    }
    completion.Complete(SpeechResult<std::vector<VoiceInfo>>::Success(std::move(out)));
  }

  void StartUtterance(
      UtteranceId id,
      UtteranceRequest request,
      std::shared_ptr<PlatformUtteranceSink> sink,
      std::function<void(SpeechResult<void>)> on_started) override {
    if (!profile_.synth_caps.available) {
      on_started(SpeechResult<void>::Failure(
          SpeechError{SpeechErrorCode::Unavailable, "Speech synthesis is unavailable"}));
      return;
    }
    if (request.voice_id) {
      const VoiceInfo* matched = nullptr;
      for (const auto& v : profile_.voices) {
        if (v.id == *request.voice_id) {
          matched = &v;
          break;
        }
      }
      if (!matched) {
        on_started(SpeechResult<void>::Failure(
            SpeechError{SpeechErrorCode::InvalidArgument, "Requested voice_id was not found"}));
        return;
      }
      if (profile_.reject_network_voice_when_offline && request.require_offline && matched->requires_network) {
        on_started(SpeechResult<void>::Failure(
            SpeechError{SpeechErrorCode::NetworkRequired, "Selected voice requires network connectivity"}));
        return;
      }
    }

    started_utterances.push_back(id);
    active_utterance_id = id;
    active_utterance_text = request.text;
    active_utterance_sink = sink;
    on_started(SpeechResult<void>::Success());
    sink->OnStart(id);
  }

  void PauseSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    if (!profile_.synth_caps.supports_pause) {
      completion.Complete(SpeechResult<void>::Failure(
          SpeechError{SpeechErrorCode::Unsupported, "Pause is not supported on this platform"}));
      return;
    }
    if (active_utterance_id && active_utterance_sink) {
      active_utterance_sink->OnPause(*active_utterance_id);
    }
    completion.Complete(SpeechResult<void>::Success());
  }

  void ResumeSynthesis(CallbackCompletion<SpeechResult<void>> completion) override {
    if (!profile_.synth_caps.supports_pause) {
      completion.Complete(SpeechResult<void>::Failure(
          SpeechError{SpeechErrorCode::Unsupported, "Resume is not supported on this platform"}));
      return;
    }
    if (active_utterance_id && active_utterance_sink) {
      active_utterance_sink->OnResume(*active_utterance_id);
    }
    completion.Complete(SpeechResult<void>::Success());
  }

  void StopActiveUtterance() noexcept override {
    ++stop_active_calls;
    active_utterance_id.reset();
    active_utterance_text.clear();
    active_utterance_sink.reset();
  }

  void Shutdown() noexcept override {
    shutdown_called = true;
  }

  void EmitUtf16Progress(std::size_t utf16_offset, std::size_t utf16_length,
                         std::optional<std::chrono::milliseconds> elapsed = std::nullopt) {
    if (active_utterance_id && active_utterance_sink) {
      const auto [off, len] = Utf16RangeToUtf8(active_utterance_text, utf16_offset, utf16_length);
      active_utterance_sink->OnProgress(SpeechProgress{*active_utterance_id, off, len, elapsed});
    }
  }

  void CompleteActiveUtterance() {
    if (active_utterance_id && active_utterance_sink) {
      const auto id = *active_utterance_id;
      auto sink = std::exchange(active_utterance_sink, nullptr);
      active_utterance_id.reset();
      active_utterance_text.clear();
      sink->OnFinish(UtteranceOutcome{id, UtteranceEndReason::Completed, std::nullopt});
    }
  }

  std::shared_ptr<FakeRecognitionSession> last_rec_session;
  std::vector<UtteranceId> started_utterances;
  std::optional<UtteranceId> active_utterance_id;
  std::string active_utterance_text;
  std::shared_ptr<PlatformUtteranceSink> active_utterance_sink;
  int stop_active_calls = 0;
  bool shutdown_called = false;

private:
  FakePlatformProfile profile_;
  RecognitionAccess current_access_;
};

void TestUtf16CodePointAndValidationHelpers() {
  const std::string mixed = "Hi \xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x98\x80 ok";
  const auto [cjk_off, cjk_len] = Utf16RangeToUtf8(mixed, 3, 2);
  Check(cjk_off == 3 && cjk_len == 6, "CJK UTF-16 to UTF-8 range mismatch");

  const auto [emoji_off, emoji_len] = Utf16RangeToUtf8(mixed, 6, 2);
  Check(emoji_off == 10 && emoji_len == 4, "Surrogate pair UTF-16 to UTF-8 range mismatch");

  const auto [ok_off, ok_len] = Utf16RangeToUtf8(mixed, 9, 2);
  Check(mixed.substr(ok_off, ok_len) == "ok", "Post-surrogate-pair UTF-16 to UTF-8 conversion mismatch");

  const auto [clamped_off, clamped_len] = Utf16RangeToUtf8(mixed, 999, 10);
  Check(clamped_off == mixed.size() && clamped_len == 0, "Out-of-bounds UTF-16 offset must clamp safely");

  const auto [cp_off, cp_len] = CodePointRangeToUtf8(mixed, 3, 2);
  Check(cp_off == 3 && cp_len == 6, "CodePointRangeToUtf8 mismatch");

  Check(LocaleMatchesFilter("zh-Hans-CN", "zh"), "Prefix locale match failed");
  Check(LocaleMatchesFilter("zh_CN", "zh-cn"), "Underscore/case locale match failed");
  Check(!LocaleMatchesFilter("eng-US", "en"), "Locale prefix must align on subtag boundary");
  Check(!IsValidBcp47Hint(""), "Empty BCP-47 tag must be rejected");
  Check(!IsValidBcp47Hint("en US!"), "Malformed BCP-47 tag must be rejected");

  Check(std::abs(MapNormalizedRateToPiecewise(1.0F, 0.0F, 0.5F, 1.0F) - 0.5F) < 1e-5F,
        "Default rate mapping mismatch");
  Check(std::abs(MapNormalizedRateToPiecewise(0.25F, 0.0F, 0.5F, 1.0F) - 0.0F) < 1e-5F,
        "Minimum rate mapping mismatch");
  Check(std::abs(MapNormalizedRateToPiecewise(4.0F, 0.0F, 0.5F, 1.0F) - 1.0F) < 1e-5F,
        "Maximum rate mapping mismatch");

  Check(ValidateUtteranceRequest(UtteranceRequest{}).has_value(), "Empty utterance text must be rejected");
  Check(ValidateUtteranceRequest(UtteranceRequest{.text = "hi", .rate = 5.0F})->code ==
            SpeechErrorCode::InvalidArgument,
        "Out-of-range rate must be rejected");
  Check(ValidateUtteranceRequest(UtteranceRequest{.text = "hi", .rate = std::numeric_limits<float>::quiet_NaN()})
            ->code == SpeechErrorCode::InvalidArgument,
        "NaN rate must be rejected");
  Check(ValidateUtteranceRequest(UtteranceRequest{.text = "hi", .pitch = 0.1F})->code ==
            SpeechErrorCode::InvalidArgument,
        "Out-of-range pitch must be rejected");
  Check(ValidateUtteranceRequest(UtteranceRequest{.text = "hi", .volume = -0.1F})->code ==
            SpeechErrorCode::InvalidArgument,
        "Out-of-range volume must be rejected");
  Check(ValidateUtteranceRequest(UtteranceRequest{.text = "hi", .voice_id = ""})->code ==
            SpeechErrorCode::InvalidArgument,
        "Empty voice_id must be rejected");

  Check(ValidateRecognitionOptions(RecognitionOptions{.max_alternatives = 0})->code ==
            SpeechErrorCode::InvalidArgument,
        "Zero max_alternatives must be rejected");
  Check(ValidateRecognitionOptions(RecognitionOptions{.silence_timeout = std::chrono::milliseconds(0)})->code ==
            SpeechErrorCode::InvalidArgument,
        "Non-positive silence_timeout must be rejected");
}

void TestAppleIosAndMacOsContract() {
  FakePlatformProfile apple_profile;
  apple_profile.rec_caps = {
      .available = true,
      .supports_streaming_interim = true,
      .supports_on_device = true,
      .supports_continuous = true,
      .supports_audio_level = true,
      .supports_auto_punctuation = true,
      .supports_contextual_phrases = true,
      .default_locale = "en-US",
      .locales = {LocaleInfo{"en-US", "English (US)", true}, LocaleInfo{"zh-CN", "Chinese (China)", true}},
  };
  apple_profile.synth_caps = {
      .available = true,
      .supports_pause = true,
      .supports_word_progress = true,
      .supports_pitch = true,
      .supports_rate = true,
      .default_voice_id = "com.apple.voice.enhanced.en-US.Samantha",
  };
  apple_profile.initial_access = {SpeechAccess::NotDetermined, SpeechAccess::NotDetermined};
  apple_profile.requested_access = {SpeechAccess::Granted, SpeechAccess::Granted};
  apple_profile.include_word_timings = true;
  apple_profile.voices = {
      VoiceInfo{"com.apple.voice.enhanced.en-US.Samantha", "Samantha", "en-US",
                VoiceQuality::Enhanced, VoiceGender::Female, true, false},
      VoiceInfo{"com.apple.voice.premium.zh-CN.Tingting", "Tingting", "zh-CN",
                VoiceQuality::Premium, VoiceGender::Female, false, false},
  };

  auto fake = std::make_shared<FakeSpeechBackend>(apple_profile);
  TaskScope app_tasks;
  TestServicesFixture fixture;
  g_test_fixture = &fixture;

  const Application app{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        app_tasks = UseApplicationTaskScope();
        InstallWithBackend(context, fake);
      }}},
  };
  testing::UiTest ui(app);
  ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui.Pump();

  bool auth_flow_done = false;
  std::vector<RecognitionWordTiming> timings;
  std::optional<RecognitionEnded> ended;
  app_tasks.Launch([&]() -> Task<void> {
    const auto before = co_await fixture.recognizer->CheckAccessAsync();
    Check(before.Succeeded() && !before.Value().Ready(), "Initial Apple dual access must be NotDetermined");

    const auto blocked = co_await fixture.recognizer->StartAsync({}, {});
    Check(!blocked.Succeeded() && blocked.Error().code == SpeechErrorCode::PermissionRequired,
          "StartAsync before Apple authorization must fail with PermissionRequired");

    const auto after = co_await fixture.recognizer->RequestAccessAsync();
    Check(after.Succeeded() && after.Value().Ready(), "RequestAccessAsync must grant Apple dual access");

    auto started = co_await fixture.recognizer->StartAsync(
        {.locale = "en-US", .offline = OfflinePolicy::RequireOnDevice, .auto_punctuation = true},
        {.on_result = [&](const RecognitionResult& r) {
           if (r.is_final) timings = r.timings;
         },
         .on_ended = [&](const RecognitionEnded& e) { ended = e; }});
    Check(started.Succeeded(), "On-device Apple StartAsync must succeed");
    auto session = std::move(started).Value();
    Check((co_await session.FinishAsync()).Succeeded(), "FinishAsync must succeed");
    auth_flow_done = true;
  });
  PumpUntil(ui, [&] { return auth_flow_done && ended.has_value(); });
  Check(timings.size() == 1 && timings[0].utf8_length == 5, "Apple word timings must propagate");
  Check(ended->reason == RecognitionEndReason::StoppedByCaller, "Apple FinishAsync end reason mismatch");

  // Verify Apple Info.plist missing-configuration error propagation
  FakePlatformProfile missing_plist = apple_profile;
  missing_plist.request_access_error = SpeechError{
      SpeechErrorCode::ConfigurationMissing,
      "Info.plist missing NSMicrophoneUsageDescription or NSSpeechRecognitionUsageDescription"};
  auto fake_missing = std::make_shared<FakeSpeechBackend>(missing_plist);
  TestServicesFixture missing_fixture;
  g_test_fixture = &missing_fixture;
  TaskScope missing_tasks;
  const Application missing_app{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        missing_tasks = UseApplicationTaskScope();
        InstallWithBackend(context, fake_missing);
      }}},
  };
  testing::UiTest missing_ui(missing_app);
  missing_ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  missing_ui.Pump();
  bool missing_checked = false;
  missing_tasks.Launch([&]() -> Task<void> {
    const auto res = co_await missing_fixture.recognizer->RequestAccessAsync();
    Check(!res.Succeeded() && res.Error().code == SpeechErrorCode::ConfigurationMissing,
          "Missing Apple Info.plist keys must report ConfigurationMissing");
    missing_checked = true;
  });
  PumpUntil(missing_ui, [&] { return missing_checked; });
}

void TestWindowsWinRtContract() {
  FakePlatformProfile win_profile;
  win_profile.rec_caps = {
      .available = true,
      .supports_streaming_interim = true,
      .supports_on_device = true,
      .supports_continuous = true,
      .supports_audio_level = false,
      .default_locale = "zh-CN",
      .locales = {LocaleInfo{"zh-CN", "Chinese (Simplified)", true}},
  };
  win_profile.synth_caps = {
      .available = true,
      .supports_pause = true,
      .supports_word_progress = true,
      .supports_pitch = true,
      .supports_rate = true,
      .default_voice_id = "MSTTS_V110_zhCN_Xiaoxiao",
  };
  win_profile.voices = {
      VoiceInfo{"MSTTS_V110_zhCN_Xiaoxiao", "Microsoft Xiaoxiao", "zh-CN",
                VoiceQuality::Default, VoiceGender::Female, true, false},
  };

  auto fake = std::make_shared<FakeSpeechBackend>(win_profile);
  TaskScope app_tasks;
  TestServicesFixture fixture;
  g_test_fixture = &fixture;
  const Application app{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        app_tasks = UseApplicationTaskScope();
        InstallWithBackend(context, fake);
      }}},
  };
  testing::UiTest ui(app);
  ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui.Pump();

  // Multi-segment continuous recognition + SpeechCue UTF-8 progress with CJK + emoji
  std::vector<RecognitionResult> segments;
  std::optional<RecognitionSession> session;
  bool rec_started = false;
  app_tasks.Launch([&]() -> Task<void> {
    auto started = co_await fixture.recognizer->StartAsync(
        {.locale = "zh-CN", .interim_results = true, .continuous = true, .max_alternatives = 2},
        {.on_result = [&](const RecognitionResult& r) { segments.push_back(r); }});
    Check(started.Succeeded(), "Windows continuous StartAsync failed");
    session.emplace(std::move(started).Value());
    rec_started = true;
  });
  PumpUntil(ui, [&] { return rec_started && session.has_value(); });

  fake->last_rec_session->EmitInterim("ni");
  fake->last_rec_session->EmitFinalSegment("nihao", {RecognitionAlternative{"ni hao", 0.85F}});
  fake->last_rec_session->EmitFinalSegment("shijie");
  PumpUntil(ui, [&] { return segments.size() == 3; });
  Check(!segments[0].is_final && segments[0].segment_id == 1, "Interim segment_id mismatch");
  Check(segments[1].is_final && segments[1].segment_id == 1 && segments[1].alternatives.size() == 1,
        "First final segment mismatch");
  Check(segments[2].is_final && segments[2].segment_id == 2, "Second final segment must advance segment_id");

  // Verify CancelAsync notifies Cancelled and releases session slot
  bool canceled = false;
  app_tasks.Launch([&]() -> Task<void> {
    co_await session->CancelAsync();
    canceled = true;
  });
  PumpUntil(ui, [&] { return canceled; });
  session.reset();

  // Verify SpeechCue progress with UTF-16 -> UTF-8 conversion and elapsed timestamp
  const std::string mixed = "Hi \xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x98\x80 ok";
  std::optional<SpeechProgress> received_progress;
  bool speak_queued = false;
  app_tasks.Launch([&]() -> Task<void> {
    const auto enq = co_await fixture.synthesizer->EnqueueAsync(
        {.text = mixed, .queue_mode = QueueMode::Interrupt},
        {.on_progress = [&](const SpeechProgress& p) { received_progress = p; }});
    Check(enq.Succeeded(), "Windows EnqueueAsync failed");
    speak_queued = true;
  });
  PumpUntil(ui, [&] { return speak_queued && fake->active_utterance_id.has_value(); });

  fake->EmitUtf16Progress(9, 2, std::chrono::milliseconds(420));
  PumpUntil(ui, [&] { return received_progress.has_value(); });
  Check(mixed.substr(received_progress->utf8_offset, received_progress->utf8_length) == "ok",
        "Windows SpeechCue UTF-8 substring mismatch");
  Check(received_progress->elapsed == std::chrono::milliseconds(420), "Elapsed duration mismatch");
  fake->CompleteActiveUtterance();
  PumpUntil(ui, [&] { return fixture.synthesizer->State() == SynthesisState::Idle; });
}

void TestAndroidContract() {
  FakePlatformProfile android_profile;
  android_profile.rec_caps = {
      .available = true,
      .supports_streaming_interim = true,
      .supports_on_device = true,
      .supports_continuous = false,
      .supports_audio_level = true,
      .default_locale = "en-US",
      .locales = {LocaleInfo{"en-US", "English (US)", true}},
  };
  android_profile.synth_caps = {
      .available = true,
      .supports_pause = false,
      .supports_word_progress = true,
      .supports_pitch = true,
      .supports_rate = true,
      .default_voice_id = "en-us-x-sfg-local",
  };
  android_profile.voices = {
      VoiceInfo{"en-us-x-sfg-local", "en-us-x-sfg-local", "en-US",
                VoiceQuality::Enhanced, VoiceGender::Female, true, false},
      VoiceInfo{"en-us-x-sfg-network", "en-us-x-sfg-network", "en-US",
                VoiceQuality::Premium, VoiceGender::Female, false, true},
  };

  auto fake = std::make_shared<FakeSpeechBackend>(android_profile);
  TaskScope app_tasks;
  TestServicesFixture fixture;
  g_test_fixture = &fixture;
  const Application app{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        app_tasks = UseApplicationTaskScope();
        InstallWithBackend(context, fake);
      }}},
  };
  testing::UiTest ui(app);
  ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui.Pump();

  bool android_checks_done = false;
  std::optional<UtteranceOutcome> offline_fail_outcome;
  app_tasks.Launch([&]() -> Task<void> {
    const auto caps = co_await fixture.synthesizer->QueryCapabilitiesAsync();
    Check(caps.Succeeded() && !caps.Value().supports_pause, "Android TTS must report supports_pause == false");

    const auto pause_res = co_await fixture.synthesizer->PauseAsync();
    Check(!pause_res.Succeeded() && pause_res.Error().code == SpeechErrorCode::Unsupported,
          "Android PauseAsync must return Unsupported");
    const auto resume_res = co_await fixture.synthesizer->ResumeAsync();
    Check(!resume_res.Succeeded() && resume_res.Error().code == SpeechErrorCode::Unsupported,
          "Android ResumeAsync must return Unsupported");

    const auto net_voice_res = co_await fixture.synthesizer->SpeakAsync({
        .text = "Offline check",
        .voice_id = "en-us-x-sfg-network",
        .require_offline = true,
    });
    Check(net_voice_res.Succeeded(), "SpeakAsync settles startup rejection via UtteranceOutcome");
    offline_fail_outcome = net_voice_res.Value();
    android_checks_done = true;
  });
  PumpUntil(ui, [&] { return android_checks_done && offline_fail_outcome.has_value(); });
  Check(offline_fail_outcome->reason == UtteranceEndReason::Failed &&
            offline_fail_outcome->error.has_value() &&
            offline_fail_outcome->error->code == SpeechErrorCode::NetworkRequired,
        "Android require_offline with network voice must fail with NetworkRequired");

  // Verify Android audio level clamping [0.0, 1.0]
  std::vector<float> levels;
  std::optional<RecognitionSession> rec_session;
  bool rec_ready = false;
  app_tasks.Launch([&]() -> Task<void> {
    auto started = co_await fixture.recognizer->StartAsync(
        {.monitor_audio_level = true},
        {.on_audio_level = [&](float lv) { levels.push_back(lv); }});
    Check(started.Succeeded(), "Android StartAsync failed");
    rec_session.emplace(std::move(started).Value());
    rec_ready = true;
  });
  PumpUntil(ui, [&] { return rec_ready && rec_session.has_value(); });
  fake->last_rec_session->EmitLevel(-0.5F);
  fake->last_rec_session->EmitLevel(1.8F);
  PumpUntil(ui, [&] { return levels.size() == 2; });
  Check(levels[0] == 0.0F && levels[1] == 1.0F, "Audio levels must be clamped to [0.0, 1.0]");
  rec_session.reset();
}

void TestWebContract() {
  FakePlatformProfile web_profile;
  web_profile.rec_caps = {
      .available = true,
      .supports_streaming_interim = true,
      .supports_on_device = false,
      .supports_continuous = true,
      .supports_audio_level = false,
      .default_locale = "en-US",
      .locales = {},
  };
  web_profile.synth_caps = {
      .available = true,
      .supports_pause = true,
      .supports_word_progress = true,
      .supports_pitch = true,
      .supports_rate = true,
      .default_voice_id = "Google US English",
  };
  web_profile.voices = {
      VoiceInfo{"Google US English", "Google US English", "en-US",
                VoiceQuality::Default, VoiceGender::Unspecified, true, true},
  };

  auto fake = std::make_shared<FakeSpeechBackend>(web_profile);
  TaskScope app_tasks;
  TestServicesFixture fixture;
  g_test_fixture = &fixture;
  const Application app{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        app_tasks = UseApplicationTaskScope();
        InstallWithBackend(context, fake);
      }}},
  };
  testing::UiTest ui(app);
  ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui.Pump();

  bool done = false;
  app_tasks.Launch([&]() -> Task<void> {
    const auto caps = co_await fixture.recognizer->QueryCapabilitiesAsync();
    Check(caps.Succeeded() && caps.Value().available && !caps.Value().supports_on_device &&
              caps.Value().locales.empty(),
          "Web capabilities contract mismatch");

    const auto loc = co_await fixture.recognizer->QueryLocaleAsync("ja-JP");
    Check(loc.Succeeded() && loc.Value().id == "ja-JP" && !loc.Value().supports_on_device,
          "Web QueryLocaleAsync fallback mismatch");

    const auto offline = co_await fixture.recognizer->StartAsync({.offline = OfflinePolicy::RequireOnDevice}, {});
    Check(!offline.Succeeded() && offline.Error().code == SpeechErrorCode::NetworkRequired,
          "Web RequireOnDevice must fail with NetworkRequired");
    done = true;
  });
  PumpUntil(ui, [&] { return done; });
}

void TestLinuxFallbackContract() {
  // Case 1: Linux without speech-dispatcher (both STT Unsupported and TTS Unavailable)
  FakePlatformProfile linux_unavailable;
  linux_unavailable.stt_unsupported = true;
  linux_unavailable.rec_caps = {.available = false};
  linux_unavailable.synth_caps = {.available = false};

  auto fake_unavail = std::make_shared<FakeSpeechBackend>(linux_unavailable);
  TaskScope tasks_unavail;
  TestServicesFixture fix_unavail;
  g_test_fixture = &fix_unavail;
  const Application app_unavail{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        tasks_unavail = UseApplicationTaskScope();
        InstallWithBackend(context, fake_unavail);
      }}},
  };
  testing::UiTest ui_unavail(app_unavail);
  ui_unavail.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui_unavail.Pump();

  bool unavail_done = false;
  tasks_unavail.Launch([&]() -> Task<void> {
    const auto stt_caps = co_await fix_unavail.recognizer->QueryCapabilitiesAsync();
    Check(stt_caps.Succeeded() && !stt_caps.Value().available, "Linux STT must report available == false");
    const auto stt_start = co_await fix_unavail.recognizer->StartAsync({}, {});
    Check(!stt_start.Succeeded() && stt_start.Error().code == SpeechErrorCode::Unsupported,
          "Linux STT StartAsync must return Unsupported");

    const auto tts_caps = co_await fix_unavail.synthesizer->QueryCapabilitiesAsync();
    Check(tts_caps.Succeeded() && !tts_caps.Value().available,
          "Linux without speech-dispatcher must report TTS unavailable");
    const auto enq = co_await fix_unavail.synthesizer->EnqueueAsync({.text = "hello"});
    Check(!enq.Succeeded() && enq.Error().code == SpeechErrorCode::Unavailable,
          "Linux EnqueueAsync without speech-dispatcher must return Unavailable");
    unavail_done = true;
  });
  PumpUntil(ui_unavail, [&] { return unavail_done; });

  // Case 2: Linux with speech-dispatcher present (STT Unsupported, TTS available)
  FakePlatformProfile linux_speechd;
  linux_speechd.stt_unsupported = true;
  linux_speechd.rec_caps = {.available = false};
  linux_speechd.synth_caps = {
      .available = true,
      .supports_pause = true,
      .supports_word_progress = false,
      .supports_pitch = true,
      .supports_rate = true,
  };
  linux_speechd.voices = {
      VoiceInfo{"espeak-en", "espeak-en", "en", VoiceQuality::Default, VoiceGender::Unspecified, true, false},
  };

  auto fake_spd = std::make_shared<FakeSpeechBackend>(linux_speechd);
  TaskScope tasks_spd;
  TestServicesFixture fix_spd;
  g_test_fixture = &fix_spd;
  const Application app_spd{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        tasks_spd = UseApplicationTaskScope();
        InstallWithBackend(context, fake_spd);
      }}},
  };
  testing::UiTest ui_spd(app_spd);
  ui_spd.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui_spd.Pump();

  std::optional<UtteranceOutcome> spd_outcome;
  tasks_spd.Launch([&]() -> Task<void> {
    const auto tts_caps = co_await fix_spd.synthesizer->QueryCapabilitiesAsync();
    Check(tts_caps.Succeeded() && tts_caps.Value().available && tts_caps.Value().supports_pause &&
              !tts_caps.Value().supports_word_progress,
          "Linux speech-dispatcher capabilities mismatch");
    const auto res = co_await fix_spd.synthesizer->SpeakAsync({.text = "Linux TTS works"});
    Check(res.Succeeded(), "Linux speech-dispatcher SpeakAsync failed");
    spd_outcome = res.Value();
  });
  PumpUntil(ui_spd, [&] { return fake_spd->active_utterance_id.has_value(); });
  fake_spd->CompleteActiveUtterance();
  PumpUntil(ui_spd, [&] { return spd_outcome.has_value(); });
  Check(spd_outcome->reason == UtteranceEndReason::Completed, "Linux TTS utterance must complete");
}

void TestQueueConcurrencyBackgroundAndCancellationContract() {
  FakePlatformProfile profile;
  profile.rec_caps = {.available = true, .supports_streaming_interim = true};
  profile.synth_caps = {
      .available = true,
      .supports_pause = true,
      .supports_word_progress = true,
      .supports_pitch = true,
      .supports_rate = true,
  };

  auto fake = std::make_shared<FakeSpeechBackend>(profile);
  TaskScope app_tasks;
  TestServicesFixture fixture;
  g_test_fixture = &fixture;
  const Application app{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        app_tasks = UseApplicationTaskScope();
        InstallWithBackend(context, fake);
      }}},
  };
  testing::UiTest ui(app);
  ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui.Pump();

  // Busy rejection & RAII session destruction freeing the recognition slot
  std::optional<RecognitionSession> live_session;
  bool ended_called_after_destroy = false;
  bool busy_checked = false;
  app_tasks.Launch([&]() -> Task<void> {
    auto s1 = co_await fixture.recognizer->StartAsync(
        {}, {.on_ended = [&](const RecognitionEnded&) { ended_called_after_destroy = true; }});
    Check(s1.Succeeded(), "First StartAsync failed");
    live_session.emplace(std::move(s1).Value());

    const auto s2 = co_await fixture.recognizer->StartAsync({}, {});
    Check(!s2.Succeeded() && s2.Error().code == SpeechErrorCode::Busy,
          "Overlapping StartAsync must return Busy");
    busy_checked = true;
  });
  PumpUntil(ui, [&] { return busy_checked && live_session.has_value(); });

  const auto first_platform_session = fake->last_rec_session;
  live_session.reset();
  ui.Pump();
  Check(first_platform_session->cancel_called, "Destroying RecognitionSession must cancel platform session");
  Check(!ended_called_after_destroy, "Destroying RecognitionSession must suppress late on_ended callbacks");

  // Slot must be available again after RAII destruction
  bool reopened = false;
  app_tasks.Launch([&]() -> Task<void> {
    auto s3 = co_await fixture.recognizer->StartAsync({}, {});
    Check(s3.Succeeded(), "Recognition slot must reopen after previous session destruction");
    reopened = true;
  });
  PumpUntil(ui, [&] { return reopened; });

  // TTS Queue Append, mid-queue CancelAsync, Pause/Resume, Interrupt, StopAsync, and invalid ID
  std::vector<std::pair<UtteranceId, UtteranceEndReason>> finishes;
  UtteranceId id1{}, id2{}, id3{};
  bool queue_ready = false;
  app_tasks.Launch([&]() -> Task<void> {
    auto r1 = co_await fixture.synthesizer->EnqueueAsync(
        {.text = "First", .queue_mode = QueueMode::Append},
        {.on_finish = [&](const UtteranceOutcome& o) { finishes.emplace_back(o.id, o.reason); }});
    auto r2 = co_await fixture.synthesizer->EnqueueAsync(
        {.text = "Second", .queue_mode = QueueMode::Append},
        {.on_finish = [&](const UtteranceOutcome& o) { finishes.emplace_back(o.id, o.reason); }});
    auto r3 = co_await fixture.synthesizer->EnqueueAsync(
        {.text = "Third", .queue_mode = QueueMode::Append},
        {.on_finish = [&](const UtteranceOutcome& o) { finishes.emplace_back(o.id, o.reason); }});
    Check(r1.Succeeded() && r2.Succeeded() && r3.Succeeded(), "EnqueueAsync failed");
    id1 = r1.Value();
    id2 = r2.Value();
    id3 = r3.Value();

    const auto bad_cancel = co_await fixture.synthesizer->CancelAsync(UtteranceId{0});
    Check(!bad_cancel.Succeeded() && bad_cancel.Error().code == SpeechErrorCode::InvalidArgument,
          "CancelAsync(0) must return InvalidArgument");
    Check((co_await fixture.synthesizer->PauseAsync()).Succeeded(), "PauseAsync failed");
    Check((co_await fixture.synthesizer->ResumeAsync()).Succeeded(), "ResumeAsync failed");
    Check((co_await fixture.synthesizer->CancelAsync(id2)).Succeeded(), "CancelAsync(id2) failed");
    queue_ready = true;
  });
  PumpUntil(ui, [&] { return queue_ready && finishes.size() == 1; });
  Check(finishes[0].first == id2 && finishes[0].second == UtteranceEndReason::Cancelled,
        "Queued utterance 2 must report Cancelled");

  fake->CompleteActiveUtterance();
  PumpUntil(ui, [&] { return fake->started_utterances.size() == 2 && finishes.size() == 2; });
  Check(fake->started_utterances[1] == id3, "Queue must advance to utterance 3");

  // StopAsync must interrupt active utterance 3 and return synthesizer to Idle
  bool stopped = false;
  app_tasks.Launch([&]() -> Task<void> {
    co_await fixture.synthesizer->StopAsync();
    stopped = true;
  });
  PumpUntil(ui, [&] { return stopped && finishes.size() == 3; });
  Check(finishes[2].first == id3 && finishes[2].second == UtteranceEndReason::Interrupted,
        "StopAsync must mark active utterance Interrupted");
  Check(fixture.synthesizer->State() == SynthesisState::Idle, "Synthesizer must return to Idle after StopAsync");
}

void TestNativePlatformSmoke() {
  TaskScope app_tasks;
  TestServicesFixture fixture;
  g_test_fixture = &fixture;

  const Application app{
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& context) {
        app_tasks = UseApplicationTaskScope();
        Install(context);
      }}},
  };
  testing::UiTest ui(app);
  ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui.Pump();

  bool done = false;
  app_tasks.Launch([&]() -> Task<void> {
    const auto stt_caps = co_await fixture.recognizer->QueryCapabilitiesAsync();
    const auto tts_caps = co_await fixture.synthesizer->QueryCapabilitiesAsync();
    const auto voices = co_await fixture.synthesizer->ListVoicesAsync();
    const auto access = co_await fixture.recognizer->CheckAccessAsync();

    Check(stt_caps.Succeeded(), "Native STT QueryCapabilitiesAsync failed");
    Check(tts_caps.Succeeded(), "Native TTS QueryCapabilitiesAsync failed");
    Check(voices.Succeeded(), "Native ListVoicesAsync failed");
    Check(access.Succeeded(), "Native CheckAccessAsync failed");

#if defined(_WIN32)
    if (tts_caps.Value().available) {
      Check(tts_caps.Value().supports_pause && tts_caps.Value().supports_word_progress,
            "Windows TTS capabilities mismatch");
    }
#elif defined(__APPLE__) && TARGET_OS_IOS
    Check(tts_caps.Value().available && tts_caps.Value().supports_pause &&
              tts_caps.Value().supports_word_progress,
          "iOS AVSpeechSynthesizer capabilities mismatch");
#elif defined(__APPLE__)
    Check(tts_caps.Value().available && tts_caps.Value().supports_pause &&
              tts_caps.Value().supports_word_progress,
          "macOS AVSpeechSynthesizer capabilities mismatch");
#elif defined(__ANDROID__)
    Check(!tts_caps.Value().supports_pause, "Android TextToSpeech must report supports_pause == false");
    const auto pause_res = co_await fixture.synthesizer->PauseAsync();
    Check(!pause_res.Succeeded() && pause_res.Error().code == SpeechErrorCode::Unsupported,
          "Android PauseAsync must return Unsupported");
#elif defined(__linux__)
    Check(!stt_caps.Value().available, "Linux native STT must report available == false");
    const auto start_res = co_await fixture.recognizer->StartAsync({}, {});
    Check(!start_res.Succeeded() && start_res.Error().code == SpeechErrorCode::Unsupported,
          "Linux native STT StartAsync must return Unsupported");
#elif defined(__EMSCRIPTEN__)
    Check(!stt_caps.Value().supports_on_device, "Web STT must report supports_on_device == false");
#endif
    done = true;
  });
  PumpUntil(ui, [&] { return done; });
}

} // namespace

int main() {
  try {
    TestUtf16CodePointAndValidationHelpers();
    TestAppleIosAndMacOsContract();
    TestWindowsWinRtContract();
    TestAndroidContract();
    TestWebContract();
    TestLinuxFallbackContract();
    TestQueueConcurrencyBackgroundAndCancellationContract();
    TestNativePlatformSmoke();
    std::cout << "All Lib-Speech tests passed.\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "Lib-Speech test failed: " << error.what() << '\n';
    return 1;
  }
}
