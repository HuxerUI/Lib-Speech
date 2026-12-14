package org.huxerui.lib.speech;

import android.Manifest;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.speech.RecognitionListener;
import android.speech.RecognitionSupport;
import android.speech.RecognitionSupportCallback;
import android.speech.RecognizerIntent;
import android.speech.SpeechRecognizer;
import android.speech.tts.TextToSpeech;
import android.speech.tts.UtteranceProgressListener;
import android.speech.tts.Voice;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Set;

public final class AndroidSpeechBridge {
    private static final int ERR_OK = 0;
    private static final int ERR_UNSUPPORTED = 1;
    private static final int ERR_UNAVAILABLE = 2;
    private static final int ERR_PERMISSION_DENIED = 3;
    private static final int ERR_BUSY = 4;
    private static final int ERR_INVALID_ARG = 5;
    private static final int ERR_NETWORK_REQUIRED = 6;
    private static final int ERR_NETWORK_FAILED = 7;
    private static final int ERR_NO_SPEECH = 8;
    private static final int ERR_NO_MATCH = 9;
    private static final int ERR_INTERRUPTED = 10;
    private static final int ERR_FAILED = 11;

    private final Context appContext;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private long nativeHandle;

    private SpeechRecognizer recognizer;
    private long activeRecId = 0;
    private long segmentId = 1;
    private boolean recMonitorLevel = false;
    private boolean recFinishing = false;
    private boolean recEnded = false;
    private long lastLevelEmitMs = 0;

    private TextToSpeech tts;
    private boolean ttsInitializing = false;
    private boolean ttsReady = false;
    private boolean ttsInitFailed = false;
    private final List<Runnable> ttsReadyWaiters = new ArrayList<>();
    private long activeUtteranceId = 0;

    public AndroidSpeechBridge(Context context, long nativeHandle) {
        this.appContext = context.getApplicationContext();
        this.nativeHandle = nativeHandle;
    }

    public boolean hasRecordAudioPermission() {
        return appContext.checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                == PackageManager.PERMISSION_GRANTED;
    }

    public boolean isRecognitionAvailable() {
        boolean online = SpeechRecognizer.isRecognitionAvailable(appContext);
        boolean onDevice = Build.VERSION.SDK_INT >= 33
                && SpeechRecognizer.isOnDeviceRecognitionAvailable(appContext);
        return online || onDevice;
    }

    public boolean isOnDeviceRecognitionAvailable() {
        return Build.VERSION.SDK_INT >= 33
                && SpeechRecognizer.isOnDeviceRecognitionAvailable(appContext);
    }

    public String getDefaultLocale() {
        return Locale.getDefault().toLanguageTag();
    }

    public void queryRecognitionLocales(final long requestId) {
        mainHandler.post(() -> {
            if (nativeHandle == 0) {
                return;
            }
            if (Build.VERSION.SDK_INT >= 33 && SpeechRecognizer.isOnDeviceRecognitionAvailable(appContext)) {
                SpeechRecognizer temp = null;
                try {
                    temp = SpeechRecognizer.createOnDeviceSpeechRecognizer(appContext);
                    final SpeechRecognizer toClose = temp;
                    Intent intent = new Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH);
                    temp.checkRecognitionSupport(intent, mainHandler::post, new RecognitionSupportCallback() {
                        @Override
                        public void onSupportResult(RecognitionSupport support) {
                            List<String> installed = support.getInstalledOnDeviceLanguages();
                            List<String> supported = support.getSupportedOnDeviceLanguages();
                            ArrayList<String> ids = new ArrayList<>();
                            ArrayList<Boolean> onDeviceFlags = new ArrayList<>();
                            for (String tag : installed) {
                                ids.add(tag);
                                onDeviceFlags.add(true);
                            }
                            for (String tag : supported) {
                                if (!ids.contains(tag)) {
                                    ids.add(tag);
                                    onDeviceFlags.add(false);
                                }
                            }
                            String[] idArr = ids.toArray(new String[0]);
                            boolean[] devArr = new boolean[onDeviceFlags.size()];
                            for (int i = 0; i < onDeviceFlags.size(); ++i) {
                                devArr[i] = onDeviceFlags.get(i);
                            }
                            if (nativeHandle != 0) {
                                nativeOnRecognitionLocales(nativeHandle, requestId, idArr, devArr);
                            }
                            toClose.destroy();
                        }

                        @Override
                        public void onError(int error) {
                            if (nativeHandle != 0) {
                                nativeOnRecognitionLocales(nativeHandle, requestId, new String[0], new boolean[0]);
                            }
                            toClose.destroy();
                        }
                    });
                    return;
                } catch (Throwable ignored) {
                    if (temp != null) {
                        temp.destroy();
                    }
                }
            }
            nativeOnRecognitionLocales(nativeHandle, requestId, new String[0], new boolean[0]);
        });
    }

    public void startRecognition(
            final long recId,
            final String locale,
            final boolean interimResults,
            final int offlinePolicy,
            final boolean autoPunctuation,
            final boolean monitorLevel,
            final int maxAlternatives,
            final String[] contextualPhrases,
            final int silenceTimeoutMs) {
        mainHandler.post(() -> {
            if (nativeHandle == 0) {
                return;
            }
            if (!hasRecordAudioPermission()) {
                nativeOnRecognitionStartResult(nativeHandle, recId, ERR_PERMISSION_DENIED,
                        "Android RECORD_AUDIO permission is required");
                return;
            }
            boolean preferOnDevice = (offlinePolicy == 1);
            if (preferOnDevice && !isOnDeviceRecognitionAvailable()) {
                if (Build.VERSION.SDK_INT >= 33) {
                    nativeOnRecognitionStartResult(nativeHandle, recId, ERR_NETWORK_REQUIRED,
                            "On-device recognition is not available on this Android device");
                    return;
                }
            }

            destroyRecognizerOnMain();

            try {
                if (preferOnDevice && Build.VERSION.SDK_INT >= 33
                        && SpeechRecognizer.isOnDeviceRecognitionAvailable(appContext)) {
                    recognizer = SpeechRecognizer.createOnDeviceSpeechRecognizer(appContext);
                } else if (SpeechRecognizer.isRecognitionAvailable(appContext)) {
                    recognizer = SpeechRecognizer.createSpeechRecognizer(appContext);
                } else if (Build.VERSION.SDK_INT >= 33
                        && SpeechRecognizer.isOnDeviceRecognitionAvailable(appContext)) {
                    recognizer = SpeechRecognizer.createOnDeviceSpeechRecognizer(appContext);
                } else {
                    nativeOnRecognitionStartResult(nativeHandle, recId, ERR_UNAVAILABLE,
                            "No Android SpeechRecognizer service is available");
                    return;
                }
            } catch (Throwable t) {
                nativeOnRecognitionStartResult(nativeHandle, recId, ERR_FAILED,
                        t.getMessage() != null ? t.getMessage() : "Failed to create SpeechRecognizer");
                return;
            }

            activeRecId = recId;
            segmentId = 1;
            recMonitorLevel = monitorLevel;
            recFinishing = false;
            recEnded = false;
            lastLevelEmitMs = 0;

            recognizer.setRecognitionListener(new RecognitionListener() {
                @Override
                public void onReadyForSpeech(Bundle params) {
                    if (nativeHandle != 0 && activeRecId == recId && !recEnded) {
                        nativeOnRecognitionListening(nativeHandle, recId);
                    }
                }

                @Override
                public void onBeginningOfSpeech() {}

                @Override
                public void onRmsChanged(float rmsdB) {
                    if (nativeHandle == 0 || activeRecId != recId || recEnded || !recMonitorLevel) {
                        return;
                    }
                    long now = System.currentTimeMillis();
                    if (now - lastLevelEmitMs < 50) {
                        return;
                    }
                    lastLevelEmitMs = now;
                    // Android rmsdB typically ranges from -2 dB (quiet) to 10 dB (loud).
                    float normalized = Math.max(0.0f, Math.min(1.0f, (rmsdB + 2.0f) / 12.0f));
                    nativeOnRecognitionAudioLevel(nativeHandle, recId, normalized);
                }

                @Override
                public void onBufferReceived(byte[] buffer) {}

                @Override
                public void onEndOfSpeech() {}

                @Override
                public void onError(int error) {
                    if (nativeHandle == 0 || activeRecId != recId || recEnded) {
                        return;
                    }
                    recEnded = true;
                    int mapped = mapSpeechError(error);
                    if (recFinishing && (mapped == ERR_NO_SPEECH || mapped == ERR_NO_MATCH)) {
                        nativeOnRecognitionEnded(nativeHandle, recId, true, ERR_OK, "", error);
                    } else {
                        nativeOnRecognitionEnded(nativeHandle, recId, false, mapped,
                                "Android SpeechRecognizer error " + error, error);
                    }
                    destroyRecognizerOnMain();
                }

                @Override
                public void onResults(Bundle results) {
                    if (nativeHandle == 0 || activeRecId != recId || recEnded) {
                        return;
                    }
                    emitBundleResults(recId, results, true);
                    recEnded = true;
                    nativeOnRecognitionEnded(nativeHandle, recId, recFinishing, ERR_OK, "", 0);
                    destroyRecognizerOnMain();
                }

                @Override
                public void onPartialResults(Bundle partialResults) {
                    if (nativeHandle == 0 || activeRecId != recId || recEnded) {
                        return;
                    }
                    emitBundleResults(recId, partialResults, false);
                }

                @Override
                public void onEvent(int eventType, Bundle params) {}
            });

            Intent intent = new Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH);
            intent.putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM);
            intent.putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, interimResults);
            intent.putExtra(RecognizerIntent.EXTRA_MAX_RESULTS, Math.max(1, maxAlternatives));
            if (locale != null && !locale.isEmpty()) {
                intent.putExtra(RecognizerIntent.EXTRA_LANGUAGE, locale);
            }
            if (preferOnDevice) {
                intent.putExtra(RecognizerIntent.EXTRA_PREFER_OFFLINE, true);
            }
            if (silenceTimeoutMs > 0) {
                intent.putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_COMPLETE_SILENCE_LENGTH_MILLIS,
                        (long) silenceTimeoutMs);
                intent.putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_POSSIBLY_COMPLETE_SILENCE_LENGTH_MILLIS,
                        (long) silenceTimeoutMs);
            }
            if (Build.VERSION.SDK_INT >= 33) {
                if (autoPunctuation) {
                    intent.putExtra(RecognizerIntent.EXTRA_ENABLE_FORMATTING,
                            RecognizerIntent.FORMATTING_OPTIMIZE_QUALITY);
                }
                if (contextualPhrases != null && contextualPhrases.length > 0) {
                    ArrayList<String> list = new ArrayList<>();
                    for (String p : contextualPhrases) {
                        list.add(p);
                    }
                    intent.putStringArrayListExtra(RecognizerIntent.EXTRA_BIASING_STRINGS, list);
                }
            }

            try {
                recognizer.startListening(intent);
                nativeOnRecognitionStartResult(nativeHandle, recId, ERR_OK, "");
            } catch (Throwable t) {
                destroyRecognizerOnMain();
                nativeOnRecognitionStartResult(nativeHandle, recId, ERR_FAILED,
                        t.getMessage() != null ? t.getMessage() : "startListening failed");
            }
        });
    }

    public void finishRecognition(final long recId) {
        mainHandler.post(() -> {
            if (recognizer != null && activeRecId == recId && !recEnded) {
                recFinishing = true;
                try {
                    recognizer.stopListening();
                } catch (Throwable ignored) {
                }
            }
        });
    }

    public void cancelRecognition(final long recId) {
        mainHandler.post(() -> {
            if (activeRecId == recId) {
                recEnded = true;
                destroyRecognizerOnMain();
            }
        });
    }

    private void emitBundleResults(long recId, Bundle bundle, boolean isFinal) {
        if (bundle == null) {
            return;
        }
        ArrayList<String> matches = bundle.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION);
        if (matches == null || matches.isEmpty()) {
            return;
        }
        float[] scores = bundle.getFloatArray(SpeechRecognizer.CONFIDENCE_SCORES);
        String[] texts = matches.toArray(new String[0]);
        long seg = isFinal ? segmentId++ : segmentId;
        nativeOnRecognitionResult(nativeHandle, recId, seg, isFinal, texts, scores);
    }

    private void destroyRecognizerOnMain() {
        if (recognizer != null) {
            try {
                recognizer.cancel();
                recognizer.destroy();
            } catch (Throwable ignored) {
            }
            recognizer = null;
        }
        activeRecId = 0;
    }

    private static int mapSpeechError(int error) {
        switch (error) {
            case SpeechRecognizer.ERROR_NETWORK:
            case SpeechRecognizer.ERROR_NETWORK_TIMEOUT:
                return ERR_NETWORK_FAILED;
            case SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS:
                return ERR_PERMISSION_DENIED;
            case SpeechRecognizer.ERROR_RECOGNIZER_BUSY:
                return ERR_BUSY;
            case SpeechRecognizer.ERROR_SPEECH_TIMEOUT:
                return ERR_NO_SPEECH;
            case SpeechRecognizer.ERROR_NO_MATCH:
                return ERR_NO_MATCH;
            case SpeechRecognizer.ERROR_AUDIO:
                return ERR_INTERRUPTED;
            default:
                return ERR_FAILED;
        }
    }

    private void ensureTtsReadyOnMain(final Runnable action) {
        if (ttsReady || ttsInitFailed) {
            action.run();
            return;
        }
        ttsReadyWaiters.add(action);
        if (ttsInitializing) {
            return;
        }
        ttsInitializing = true;
        tts = new TextToSpeech(appContext, status -> mainHandler.post(() -> {
            ttsInitializing = false;
            if (status == TextToSpeech.SUCCESS && tts != null) {
                ttsReady = true;
                tts.setOnUtteranceProgressListener(new UtteranceProgressListener() {
                    @Override
                    public void onStart(String utteranceId) {
                        long uid = parseUtteranceId(utteranceId);
                        if (nativeHandle != 0 && uid != 0) {
                            nativeOnTtsStart(nativeHandle, uid);
                        }
                    }

                    @Override
                    public void onRangeStart(String utteranceId, int start, int end, int frame) {
                        long uid = parseUtteranceId(utteranceId);
                        if (nativeHandle != 0 && uid != 0) {
                            nativeOnTtsProgress(nativeHandle, uid, start, Math.max(0, end - start));
                        }
                    }

                    @Override
                    public void onDone(String utteranceId) {
                        long uid = parseUtteranceId(utteranceId);
                        if (nativeHandle != 0 && uid != 0) {
                            nativeOnTtsFinish(nativeHandle, uid, 0, ERR_OK, "");
                        }
                    }

                    @Override
                    public void onStop(String utteranceId, boolean interrupted) {
                        long uid = parseUtteranceId(utteranceId);
                        if (nativeHandle != 0 && uid != 0) {
                            nativeOnTtsFinish(nativeHandle, uid, 1, ERR_OK, "");
                        }
                    }

                    @Override
                    public void onError(String utteranceId) {
                        long uid = parseUtteranceId(utteranceId);
                        if (nativeHandle != 0 && uid != 0) {
                            nativeOnTtsFinish(nativeHandle, uid, 3, ERR_FAILED, "Android TTS error");
                        }
                    }

                    @Override
                    public void onError(String utteranceId, int errorCode) {
                        long uid = parseUtteranceId(utteranceId);
                        if (nativeHandle != 0 && uid != 0) {
                            int mapped = (errorCode == TextToSpeech.ERROR_NETWORK
                                    || errorCode == TextToSpeech.ERROR_NETWORK_TIMEOUT)
                                    ? ERR_NETWORK_FAILED : ERR_FAILED;
                            nativeOnTtsFinish(nativeHandle, uid, 3, mapped,
                                    "Android TTS error " + errorCode);
                        }
                    }
                });
            } else {
                ttsInitFailed = true;
            }
            List<Runnable> waiters = new ArrayList<>(ttsReadyWaiters);
            ttsReadyWaiters.clear();
            for (Runnable r : waiters) {
                r.run();
            }
        }));
    }

    public void queryTtsCapabilities(final long requestId) {
        mainHandler.post(() -> ensureTtsReadyOnMain(() -> {
            if (nativeHandle == 0) {
                return;
            }
            String defaultVoiceId = "";
            if (ttsReady && tts != null) {
                Voice def = tts.getDefaultVoice();
                if (def != null && def.getName() != null) {
                    defaultVoiceId = def.getName();
                }
            }
            nativeOnTtsCapabilities(nativeHandle, requestId, ttsReady,
                    Build.VERSION.SDK_INT >= 26, defaultVoiceId);
        }));
    }

    public void listTtsVoices(final long requestId) {
        mainHandler.post(() -> ensureTtsReadyOnMain(() -> {
            if (nativeHandle == 0) {
                return;
            }
            if (!ttsReady || tts == null) {
                nativeOnTtsVoices(nativeHandle, requestId, new String[0], new String[0],
                        new int[0], new boolean[0], new boolean[0]);
                return;
            }
            Set<Voice> voiceSet = tts.getVoices();
            Voice defaultVoice = tts.getDefaultVoice();
            String defaultName = (defaultVoice != null) ? defaultVoice.getName() : null;
            if (voiceSet == null || voiceSet.isEmpty()) {
                nativeOnTtsVoices(nativeHandle, requestId, new String[0], new String[0],
                        new int[0], new boolean[0], new boolean[0]);
                return;
            }
            int n = voiceSet.size();
            String[] ids = new String[n];
            String[] locales = new String[n];
            int[] qualities = new int[n];
            boolean[] defaults = new boolean[n];
            boolean[] networks = new boolean[n];
            int idx = 0;
            for (Voice v : voiceSet) {
                ids[idx] = v.getName() != null ? v.getName() : "";
                locales[idx] = v.getLocale() != null ? v.getLocale().toLanguageTag() : "";
                qualities[idx] = v.getQuality();
                defaults[idx] = (defaultName != null && defaultName.equals(ids[idx]));
                networks[idx] = v.isNetworkConnectionRequired();
                idx++;
            }
            nativeOnTtsVoices(nativeHandle, requestId, ids, locales, qualities, defaults, networks);
        }));
    }

    public void startUtterance(
            final long utteranceId,
            final String text,
            final String locale,
            final String voiceId,
            final float rate,
            final float pitch,
            final float volume,
            final boolean requireOffline) {
        mainHandler.post(() -> ensureTtsReadyOnMain(() -> {
            if (nativeHandle == 0) {
                return;
            }
            if (!ttsReady || tts == null) {
                nativeOnTtsStartResult(nativeHandle, utteranceId, ERR_UNAVAILABLE,
                        "Android TextToSpeech engine is unavailable");
                return;
            }

            if (voiceId != null && !voiceId.isEmpty()) {
                Voice matched = null;
                Set<Voice> voices = tts.getVoices();
                if (voices != null) {
                    for (Voice v : voices) {
                        if (voiceId.equals(v.getName())) {
                            matched = v;
                            break;
                        }
                    }
                }
                if (matched == null) {
                    nativeOnTtsStartResult(nativeHandle, utteranceId, ERR_INVALID_ARG,
                            "Requested voice_id was not found");
                    return;
                }
                if (requireOffline && matched.isNetworkConnectionRequired()) {
                    nativeOnTtsStartResult(nativeHandle, utteranceId, ERR_NETWORK_REQUIRED,
                            "Selected voice requires network connectivity");
                    return;
                }
                tts.setVoice(matched);
            } else if (locale != null && !locale.isEmpty()) {
                Locale target = Locale.forLanguageTag(locale);
                if (requireOffline) {
                    Voice offlineVoice = null;
                    Set<Voice> voices = tts.getVoices();
                    if (voices != null) {
                        for (Voice v : voices) {
                            if (!v.isNetworkConnectionRequired() && v.getLocale() != null
                                    && v.getLocale().getLanguage().equalsIgnoreCase(target.getLanguage())) {
                                offlineVoice = v;
                                if (v.getLocale().getCountry().equalsIgnoreCase(target.getCountry())) {
                                    break;
                                }
                            }
                        }
                    }
                    if (offlineVoice != null) {
                        tts.setVoice(offlineVoice);
                    } else {
                        tts.setLanguage(target);
                    }
                } else {
                    tts.setLanguage(target);
                }
            }

            tts.setSpeechRate(rate);
            tts.setPitch(pitch);
            Bundle params = new Bundle();
            params.putFloat(TextToSpeech.Engine.KEY_PARAM_VOLUME, volume);
            activeUtteranceId = utteranceId;
            int status = tts.speak(text, TextToSpeech.QUEUE_FLUSH, params, Long.toString(utteranceId));
            if (status != TextToSpeech.SUCCESS) {
                nativeOnTtsStartResult(nativeHandle, utteranceId, ERR_FAILED,
                        "Android TextToSpeech.speak failed");
                return;
            }
            nativeOnTtsStartResult(nativeHandle, utteranceId, ERR_OK, "");
        }));
    }

    public void stopTts() {
        mainHandler.post(() -> {
            activeUtteranceId = 0;
            if (tts != null && ttsReady) {
                try {
                    tts.stop();
                } catch (Throwable ignored) {
                }
            }
        });
    }

    public void shutdown() {
        mainHandler.post(() -> {
            nativeHandle = 0;
            destroyRecognizerOnMain();
            if (tts != null) {
                try {
                    tts.stop();
                    tts.shutdown();
                } catch (Throwable ignored) {
                }
                tts = null;
            }
            ttsReady = false;
            ttsReadyWaiters.clear();
        });
    }

    private static long parseUtteranceId(String id) {
        if (id == null) {
            return 0;
        }
        try {
            return Long.parseLong(id);
        } catch (NumberFormatException ignored) {
            return 0;
        }
    }

    private static native void nativeOnRecognitionLocales(
            long handle, long requestId, String[] localeIds, boolean[] onDeviceFlags);
    private static native void nativeOnRecognitionStartResult(
            long handle, long recId, int errorCode, String message);
    private static native void nativeOnRecognitionListening(long handle, long recId);
    private static native void nativeOnRecognitionAudioLevel(long handle, long recId, float level);
    private static native void nativeOnRecognitionResult(
            long handle, long recId, long segmentId, boolean isFinal, String[] texts, float[] scores);
    private static native void nativeOnRecognitionEnded(
            long handle, long recId, boolean stoppedByCaller, int errorCode, String message, int nativeCode);

    private static native void nativeOnTtsCapabilities(
            long handle, long requestId, boolean available, boolean supportsWordProgress, String defaultVoiceId);
    private static native void nativeOnTtsVoices(
            long handle, long requestId, String[] ids, String[] locales, int[] qualities,
            boolean[] defaults, boolean[] networks);
    private static native void nativeOnTtsStartResult(
            long handle, long utteranceId, int errorCode, String message);
    private static native void nativeOnTtsStart(long handle, long utteranceId);
    private static native void nativeOnTtsProgress(long handle, long utteranceId, int utf16Offset, int utf16Len);
    private static native void nativeOnTtsFinish(
            long handle, long utteranceId, int endReason, int errorCode, String message);
}
