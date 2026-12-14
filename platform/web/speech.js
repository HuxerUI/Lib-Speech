(function (globalScope) {
  "use strict";

  const SpeechRecognitionCtor =
    globalScope.SpeechRecognition || globalScope.webkitSpeechRecognition || null;
  const synth =
    typeof globalScope.speechSynthesis !== "undefined" ? globalScope.speechSynthesis : null;

  let activeRec = null;
  let activeRecId = 0;
  let activeRecFinishing = false;
  let activeUtteranceId = 0;

  function isSecureContextSupported() {
    if (typeof globalScope.isSecureContext === "boolean") {
      return globalScope.isSecureContext;
    }
    return true;
  }

  function mapWebRecognitionError(err) {
    switch (err) {
      case "not-allowed":
      case "service-not-allowed":
        return "permission";
      case "audio-capture":
        return "unavailable";
      case "network":
        return "network";
      case "no-speech":
        return "no-speech";
      case "aborted":
        return "interrupted";
      case "language-not-supported":
        return "unavailable";
      default:
        return "failed";
    }
  }

  function loadVoicesAsync(callback) {
    if (!synth) {
      callback([]);
      return;
    }
    const current = synth.getVoices();
    if (current && current.length > 0) {
      callback(current);
      return;
    }
    let settled = false;
    const finish = function () {
      if (settled) return;
      settled = true;
      try {
        synth.removeEventListener("voiceschanged", onVoicesChanged);
      } catch (_) {}
      callback(synth.getVoices() || []);
    };
    const onVoicesChanged = function () {
      finish();
    };
    try {
      synth.addEventListener("voiceschanged", onVoicesChanged);
    } catch (_) {}
    setTimeout(finish, 400);
  }

  globalScope.__huxeruiSpeech = {
    queryRecognitionCapabilities: function () {
      const available = Boolean(SpeechRecognitionCtor && isSecureContextSupported());
      return {
        available: available,
        defaultLocale:
          (typeof navigator !== "undefined" && navigator.language) ? navigator.language : "",
      };
    },

    startRecognition: function (recId, opts) {
      if (!SpeechRecognitionCtor || !isSecureContextSupported()) {
        return { ok: false, kind: "unsupported", message: "Web SpeechRecognition API is not available" };
      }
      if (opts.requireOnDevice) {
        return {
          ok: false,
          kind: "network-required",
          message: "Web SpeechRecognition does not guarantee on-device offline recognition",
        };
      }
      if (activeRec) {
        try {
          activeRec.abort();
        } catch (_) {}
        activeRec = null;
      }

      const rec = new SpeechRecognitionCtor();
      rec.interimResults = Boolean(opts.interimResults);
      rec.continuous = Boolean(opts.continuous);
      rec.maxAlternatives = Math.max(1, opts.maxAlternatives || 1);
      if (opts.locale) {
        rec.lang = opts.locale;
      }

      activeRec = rec;
      activeRecId = recId;
      activeRecFinishing = false;
      let ended = false;

      rec.onstart = function () {
        if (activeRecId === recId && !ended && Module.huxeruiSpeechOnRecListening) {
          Module.huxeruiSpeechOnRecListening(recId);
        }
      };

      rec.onresult = function (event) {
        if (activeRecId !== recId || ended) return;
        for (let i = event.resultIndex; i < event.results.length; ++i) {
          const item = event.results[i];
          if (!item || item.length === 0) continue;
          const texts = [];
          const confs = [];
          for (let j = 0; j < item.length; ++j) {
            texts.push(item[j].transcript || "");
            confs.push(typeof item[j].confidence === "number" ? item[j].confidence : -1);
          }
          if (Module.huxeruiSpeechOnRecResult) {
            Module.huxeruiSpeechOnRecResult(recId, i + 1, Boolean(item.isFinal), texts, confs);
          }
        }
      };

      rec.onerror = function (event) {
        if (activeRecId !== recId || ended) return;
        ended = true;
        activeRec = null;
        const kind = mapWebRecognitionError(event.error);
        if (Module.huxeruiSpeechOnRecEnded) {
          Module.huxeruiSpeechOnRecEnded(
            recId,
            activeRecFinishing,
            kind,
            event.message || event.error || "Web recognition error",
            event.error || ""
          );
        }
      };

      rec.onend = function () {
        if (activeRecId !== recId || ended) return;
        ended = true;
        activeRec = null;
        if (Module.huxeruiSpeechOnRecEnded) {
          Module.huxeruiSpeechOnRecEnded(recId, activeRecFinishing, "ok", "", "");
        }
      };

      try {
        rec.start();
        return { ok: true, kind: "ok", message: "" };
      } catch (e) {
        activeRec = null;
        return { ok: false, kind: "failed", message: String(e && e.message ? e.message : e) };
      }
    },

    finishRecognition: function (recId) {
      if (activeRec && activeRecId === recId) {
        activeRecFinishing = true;
        try {
          activeRec.stop();
        } catch (_) {}
      }
    },

    cancelRecognition: function (recId) {
      if (activeRec && activeRecId === recId) {
        const rec = activeRec;
        activeRec = null;
        activeRecId = 0;
        try {
          rec.abort();
        } catch (_) {}
      }
    },

    querySynthesisCapabilities: function (reqId) {
      if (!synth || typeof SpeechSynthesisUtterance === "undefined") {
        if (Module.huxeruiSpeechOnTtsCaps) {
          Module.huxeruiSpeechOnTtsCaps(reqId, false, "");
        }
        return;
      }
      loadVoicesAsync(function (voices) {
        let defaultId = "";
        for (let i = 0; i < voices.length; ++i) {
          if (voices[i].default) {
            defaultId = voices[i].voiceURI || voices[i].name || "";
            break;
          }
        }
        if (Module.huxeruiSpeechOnTtsCaps) {
          Module.huxeruiSpeechOnTtsCaps(reqId, true, defaultId);
        }
      });
    },

    listVoices: function (reqId) {
      loadVoicesAsync(function (voices) {
        const payload = [];
        for (let i = 0; i < voices.length; ++i) {
          const v = voices[i];
          payload.push({
            id: v.voiceURI || v.name || "",
            name: v.name || "",
            locale: v.lang || "",
            isDefault: Boolean(v.default),
            requiresNetwork: !Boolean(v.localService),
          });
        }
        if (Module.huxeruiSpeechOnTtsVoices) {
          Module.huxeruiSpeechOnTtsVoices(reqId, payload);
        }
      });
    },

    startUtterance: function (uid, req) {
      if (!synth || typeof SpeechSynthesisUtterance === "undefined") {
        return { ok: false, kind: "unsupported", message: "Web speechSynthesis API is not available" };
      }
      const utt = new SpeechSynthesisUtterance(req.text || "");
      utt.rate = Math.max(0.1, Math.min(10.0, req.rate || 1.0));
      utt.pitch = Math.max(0.0, Math.min(2.0, req.pitch || 1.0));
      utt.volume = Math.max(0.0, Math.min(1.0, req.volume != null ? req.volume : 1.0));

      const voices = synth.getVoices() || [];
      if (req.voiceId) {
        let matched = null;
        for (let i = 0; i < voices.length; ++i) {
          if ((voices[i].voiceURI || voices[i].name) === req.voiceId) {
            matched = voices[i];
            break;
          }
        }
        if (!matched) {
          return { ok: false, kind: "invalid", message: "Requested voice_id was not found" };
        }
        if (req.requireOffline && !matched.localService) {
          return { ok: false, kind: "network-required", message: "Selected browser voice requires network" };
        }
        utt.voice = matched;
      } else if (req.locale) {
        utt.lang = req.locale;
      }

      activeUtteranceId = uid;
      let finished = false;

      utt.onstart = function () {
        if (activeUtteranceId === uid && !finished && Module.huxeruiSpeechOnTtsStart) {
          Module.huxeruiSpeechOnTtsStart(uid);
        }
      };
      utt.onboundary = function (ev) {
        if (activeUtteranceId === uid && !finished && Module.huxeruiSpeechOnTtsProgress) {
          Module.huxeruiSpeechOnTtsProgress(
            uid,
            typeof ev.charIndex === "number" ? ev.charIndex : 0,
            typeof ev.charLength === "number" ? ev.charLength : 0,
            typeof ev.elapsedTime === "number" ? ev.elapsedTime : -1
          );
        }
      };
      utt.onpause = function () {
        if (activeUtteranceId === uid && !finished && Module.huxeruiSpeechOnTtsPause) {
          Module.huxeruiSpeechOnTtsPause(uid);
        }
      };
      utt.onresume = function () {
        if (activeUtteranceId === uid && !finished && Module.huxeruiSpeechOnTtsResume) {
          Module.huxeruiSpeechOnTtsResume(uid);
        }
      };
      utt.onend = function () {
        if (finished) return;
        finished = true;
        if (activeUtteranceId === uid) activeUtteranceId = 0;
        if (Module.huxeruiSpeechOnTtsFinish) {
          Module.huxeruiSpeechOnTtsFinish(uid, "completed", "ok", "");
        }
      };
      utt.onerror = function (ev) {
        if (finished) return;
        finished = true;
        if (activeUtteranceId === uid) activeUtteranceId = 0;
        const errName = ev && ev.error ? ev.error : "failed";
        const isInterrupt = errName === "interrupted" || errName === "canceled";
        if (Module.huxeruiSpeechOnTtsFinish) {
          Module.huxeruiSpeechOnTtsFinish(
            uid,
            isInterrupt ? "interrupted" : "failed",
            isInterrupt ? "interrupted" : "failed",
            errName
          );
        }
      };

      try {
        synth.cancel();
        synth.speak(utt);
        return { ok: true, kind: "ok", message: "" };
      } catch (e) {
        return { ok: false, kind: "failed", message: String(e && e.message ? e.message : e) };
      }
    },

    pauseTts: function () {
      if (!synth) return false;
      synth.pause();
      return true;
    },

    resumeTts: function () {
      if (!synth) return false;
      synth.resume();
      return true;
    },

    stopTts: function () {
      activeUtteranceId = 0;
      if (synth) {
        try {
          synth.cancel();
        } catch (_) {}
      }
    },
  };
})(typeof globalThis !== "undefined" ? globalThis : window);
