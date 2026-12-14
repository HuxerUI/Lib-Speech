#include <huxerui/huxerui.h>
#include <huxerui/speech.h>

#include <memory>
#include <optional>
#include <sstream>
#include <string>

using namespace huxerui;
using namespace huxerui::speech;

namespace {

std::string StateLabel(RecognitionState state) {
  switch (state) {
    case RecognitionState::Starting: return "Starting";
    case RecognitionState::Listening: return "Listening";
    case RecognitionState::Finalizing: return "Finalizing";
    case RecognitionState::Stopped: return "Stopped";
    case RecognitionState::Failed: return "Failed";
  }
  return "Unknown";
}

std::string SynthStateLabel(SynthesisState state) {
  switch (state) {
    case SynthesisState::Idle: return "Idle";
    case SynthesisState::Speaking: return "Speaking";
    case SynthesisState::Paused: return "Paused";
  }
  return "Unknown";
}

} // namespace

[[huxerui::composable]]
View SpeechStudio() {
  const auto tasks = UseTaskScope();
  const auto recognizer = UseService<SpeechRecognizer>();
  const auto synthesizer = UseService<SpeechSynthesizer>();

  const auto stt_info = UseState(std::string("Click Query Capabilities to inspect native speech engines."));
  const auto stt_status = UseState(std::string("Stopped"));
  const auto stt_transcript = UseState(std::string{});
  const auto stt_interim = UseState(std::string{});
  const auto stt_level = UseState(0.0F);
  const auto active_session = UseState(std::shared_ptr<RecognitionSession>{});

  const auto tts_text = UseState(
      std::string("Hello from HuxerUI Speech. Native text-to-speech supports rate, pitch, interruption, and word progress."));
  const auto tts_status = UseState(std::string("Idle"));
  const auto tts_progress = UseState(std::string("No active utterance"));
  const auto tts_voices_summary = UseState(std::string{});
  const auto tts_rate = UseState(1.0F);
  const auto tts_pitch = UseState(1.0F);

  return Column{
      Text("HuxerUI Lib-Speech Preview"),
      Text(stt_info),
      Row{
          Button("Query Capabilities").OnClick([tasks, recognizer, synthesizer, stt_info, tts_voices_summary] {
            tasks.Launch([recognizer, synthesizer, stt_info, tts_voices_summary]() -> Task<void> {
              const auto rec_caps = co_await recognizer->QueryCapabilitiesAsync();
              const auto tts_caps = co_await synthesizer->QueryCapabilitiesAsync();
              const auto voices = co_await synthesizer->ListVoicesAsync();
              std::ostringstream summary;
              if (rec_caps.Succeeded()) {
                const auto& c = rec_caps.Value();
                summary << "STT: " << (c.available ? "Available" : "Unavailable")
                        << " | On-Device: " << (c.supports_on_device ? "Yes" : "No")
                        << " | Locales: " << c.locales.size()
                        << " | Default: " << (c.default_locale.empty() ? "-" : c.default_locale);
              } else {
                summary << "STT query error: " << rec_caps.Error().message;
              }
              summary << "\n";
              if (tts_caps.Succeeded()) {
                const auto& c = tts_caps.Value();
                summary << "TTS: " << (c.available ? "Available" : "Unavailable")
                        << " | Pause: " << (c.supports_pause ? "Yes" : "No")
                        << " | Progress: " << (c.supports_word_progress ? "Yes" : "No");
              } else {
                summary << "TTS query error: " << tts_caps.Error().message;
              }
              stt_info = summary.str();
              if (voices.Succeeded()) {
                tts_voices_summary = "Voices discovered: " + std::to_string(voices.Value().size());
              }
            });
          }),
          Button("Request STT Access").OnClick([tasks, recognizer, stt_status] {
            tasks.Launch([recognizer, stt_status]() -> Task<void> {
              const auto access = co_await recognizer->RequestAccessAsync();
              if (!access.Succeeded()) {
                stt_status = "Access error: " + access.Error().message;
              } else {
                stt_status = access.Value().Ready() ? "Access Ready" : "Access Incomplete";
              }
            });
          }),
      },
      Text("Speech Recognition (STT): " + stt_status.Get()),
      Row{
          Button("Start Listening").OnClick(
              [tasks, recognizer, synthesizer, active_session, stt_status, stt_transcript, stt_interim, stt_level] {
                tasks.Launch([recognizer, synthesizer, active_session, stt_status, stt_transcript, stt_interim,
                              stt_level]() -> Task<void> {
                  co_await synthesizer->StopAsync();
                  stt_interim = std::string{};
                  RecognitionOptions opts;
                  opts.interim_results = true;
                  opts.continuous = true;
                  opts.monitor_audio_level = true;

                  RecognitionCallbacks cbs;
                  cbs.on_state_changed = [stt_status](RecognitionState state) {
                    stt_status = StateLabel(state);
                  };
                  cbs.on_audio_level = [stt_level](float level) {
                    stt_level = level;
                  };
                  cbs.on_result = [stt_transcript, stt_interim](const RecognitionResult& res) {
                    if (res.is_final) {
                      const std::string prev = stt_transcript.Get();
                      stt_transcript = prev.empty() ? res.text : (prev + " " + res.text);
                      stt_interim = std::string{};
                    } else {
                      stt_interim = res.text;
                    }
                  };
                  cbs.on_ended = [active_session, stt_status](const RecognitionEnded& ended) {
                    active_session = std::shared_ptr<RecognitionSession>{};
                    if (ended.error) {
                      stt_status = "Ended: " + ended.error->message;
                    } else {
                      stt_status = "Stopped";
                    }
                  };

                  auto started = co_await recognizer->StartAsync(std::move(opts), std::move(cbs));
                  if (!started.Succeeded()) {
                    stt_status = "Start failed: " + started.Error().message;
                    co_return;
                  }
                  active_session = std::make_shared<RecognitionSession>(std::move(started).Value());
                });
              }),
          Button("Finish").OnClick([tasks, active_session, stt_status] {
            if (const auto session = active_session.Get()) {
              tasks.Launch([session, stt_status]() -> Task<void> {
                const auto result = co_await session->FinishAsync();
                if (!result.Succeeded()) {
                  stt_status = "Finish failed: " + result.Error().message;
                }
              });
            }
          }),
          Button("Cancel").OnClick([tasks, active_session] {
            if (const auto session = active_session.Get()) {
              tasks.Launch([session, active_session]() -> Task<void> {
                co_await session->CancelAsync();
                active_session = std::shared_ptr<RecognitionSession>{};
              });
            }
          }),
      },
      Text("Final: " + stt_transcript.Get()),
      Text("Interim: " + stt_interim.Get()),
      Text("Text-to-Speech (TTS): " + tts_status.Get() + " | " + tts_voices_summary.Get()),
      Text(tts_progress),
      Row{
          Button("Speak (Interrupt)").OnClick([tasks, synthesizer, tts_text, tts_rate, tts_pitch, tts_status, tts_progress] {
            tasks.Launch([synthesizer, tts_text, tts_rate, tts_pitch, tts_status, tts_progress]() -> Task<void> {
              UtteranceRequest req;
              req.text = tts_text.Get();
              req.rate = tts_rate.Get();
              req.pitch = tts_pitch.Get();
              req.queue_mode = QueueMode::Interrupt;

              UtteranceCallbacks cbs;
              cbs.on_start = [tts_status, synthesizer](UtteranceId) {
                tts_status = SynthStateLabel(synthesizer->State());
              };
              cbs.on_progress = [tts_progress, text = req.text](const SpeechProgress& p) {
                const std::string word =
                    (p.utf8_offset < text.size()) ? text.substr(p.utf8_offset, p.utf8_length) : std::string{};
                tts_progress = "Offset " + std::to_string(p.utf8_offset) + " (" + word + ")";
              };
              cbs.on_pause = [tts_status](UtteranceId) { tts_status = "Paused"; };
              cbs.on_resume = [tts_status](UtteranceId) { tts_status = "Speaking"; };
              cbs.on_finish = [tts_status, tts_progress](const UtteranceOutcome& outcome) {
                tts_status = "Idle";
                if (outcome.error) {
                  tts_progress = "Error: " + outcome.error->message;
                } else {
                  tts_progress = (outcome.reason == UtteranceEndReason::Completed) ? "Completed" : "Interrupted";
                }
              };

              const auto result = co_await synthesizer->EnqueueAsync(std::move(req), std::move(cbs));
              if (!result.Succeeded()) {
                tts_progress = "Enqueue failed: " + result.Error().message;
              }
            });
          }),
          Button("Queue Sentence").OnClick([tasks, synthesizer, tts_progress] {
            tasks.Launch([synthesizer, tts_progress]() -> Task<void> {
              UtteranceRequest req;
              req.text = "Appended sentence in queue mode.";
              req.queue_mode = QueueMode::Append;
              const auto res = co_await synthesizer->EnqueueAsync(std::move(req));
              if (!res.Succeeded()) {
                tts_progress = "Queue failed: " + res.Error().message;
              }
            });
          }),
          Button("Pause").OnClick([tasks, synthesizer, tts_progress] {
            tasks.Launch([synthesizer, tts_progress]() -> Task<void> {
              const auto res = co_await synthesizer->PauseAsync();
              if (!res.Succeeded()) {
                tts_progress = "Pause: " + res.Error().message;
              }
            });
          }),
          Button("Resume").OnClick([tasks, synthesizer, tts_progress] {
            tasks.Launch([synthesizer, tts_progress]() -> Task<void> {
              const auto res = co_await synthesizer->ResumeAsync();
              if (!res.Succeeded()) {
                tts_progress = "Resume: " + res.Error().message;
              }
            });
          }),
          Button("Stop").OnClick([tasks, synthesizer] {
            tasks.Launch([synthesizer]() -> Task<void> {
              co_await synthesizer->StopAsync();
            });
          }),
      },
      Row{
          Button("Rate 0.75x").OnClick([tts_rate] { tts_rate = 0.75F; }),
          Button("Rate 1.0x").OnClick([tts_rate] { tts_rate = 1.0F; }),
          Button("Rate 1.5x").OnClick([tts_rate] { tts_rate = 1.5F; }),
          Button("Pitch 0.8x").OnClick([tts_pitch] { tts_pitch = 0.8F; }),
          Button("Pitch 1.2x").OnClick([tts_pitch] { tts_pitch = 1.2F; }),
      },
  };
}

View App() {
  return SpeechStudio();
}

const Application application{
    App,
    {
        .window = {
            .title = "Lib-Speech Preview",
        },
        .application_hooks = {huxerui::speech::Install},
    }
};
