// Re-export the public header under the stable Speech module name.

module;

#include <typeinfo>
#include <huxerui/speech.h>

export module huxerui.speech;

export import huxerui;

export namespace huxerui::speech {
    using huxerui::speech::SpeechErrorCode;
    using huxerui::speech::SpeechError;
    using huxerui::speech::SpeechResult;
    using huxerui::speech::SpeechAccess;
    using huxerui::speech::RecognitionAccess;
    using huxerui::speech::OfflinePolicy;
    using huxerui::speech::LocaleInfo;
    using huxerui::speech::RecognitionCapabilities;
    using huxerui::speech::RecognitionOptions;
    using huxerui::speech::RecognitionAlternative;
    using huxerui::speech::RecognitionWordTiming;
    using huxerui::speech::RecognitionResult;
    using huxerui::speech::RecognitionState;
    using huxerui::speech::RecognitionEndReason;
    using huxerui::speech::RecognitionEnded;
    using huxerui::speech::RecognitionCallbacks;
    using huxerui::speech::RecognitionSession;
    using huxerui::speech::SpeechRecognizer;
    using huxerui::speech::VoiceQuality;
    using huxerui::speech::VoiceGender;
    using huxerui::speech::VoiceInfo;
    using huxerui::speech::SynthesisCapabilities;
    using huxerui::speech::UtteranceId;
    using huxerui::speech::QueueMode;
    using huxerui::speech::UtteranceRequest;
    using huxerui::speech::SpeechProgress;
    using huxerui::speech::UtteranceEndReason;
    using huxerui::speech::UtteranceOutcome;
    using huxerui::speech::SynthesisState;
    using huxerui::speech::UtteranceCallbacks;
    using huxerui::speech::SpeechSynthesizer;
    using huxerui::speech::Install;
}
