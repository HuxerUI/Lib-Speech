#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <huxerui/speech.h>

namespace huxerui::speech::detail {

constexpr float kMinRate = 0.25F;
constexpr float kMaxRate = 4.0F;
constexpr float kMinPitch = 0.5F;
constexpr float kMaxPitch = 2.0F;
constexpr float kMinVolume = 0.0F;
constexpr float kMaxVolume = 1.0F;

inline std::string NormalizeLocaleTag(std::string_view tag) {
  std::string out;
  out.reserve(tag.size());
  for (unsigned char c : tag) {
    if (c == '_') {
      out.push_back('-');
    } else if (!std::isspace(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return out;
}

inline bool LocaleMatchesFilter(std::string_view locale, std::string_view filter) {
  const std::string norm_filter = NormalizeLocaleTag(filter);
  if (norm_filter.empty()) {
    return true;
  }
  const std::string norm_locale = NormalizeLocaleTag(locale);
  if (norm_locale.size() < norm_filter.size()) {
    return false;
  }
  if (norm_locale.compare(0, norm_filter.size(), norm_filter) != 0) {
    return false;
  }
  return norm_locale.size() == norm_filter.size() || norm_locale[norm_filter.size()] == '-';
}

inline bool IsValidBcp47Hint(std::string_view tag) {
  if (tag.empty() || tag.size() > 64) {
    return false;
  }
  for (unsigned char c : tag) {
    if (!(std::isalnum(c) || c == '-' || c == '_')) {
      return false;
    }
  }
  return true;
}

/// Converts a UTF-16 code-unit offset and length into a clamped UTF-8 byte (offset, length) pair
/// aligned to UTF-8 code-point boundaries in `utf8`.
inline std::pair<std::size_t, std::size_t> Utf16RangeToUtf8(
    std::string_view utf8, std::size_t utf16_offset, std::size_t utf16_length) noexcept {
  std::size_t utf16_pos = 0;
  std::size_t byte_pos = 0;
  std::optional<std::size_t> start_byte;
  const std::size_t target_end = utf16_offset + utf16_length;
  std::optional<std::size_t> end_byte;

  while (byte_pos < utf8.size()) {
    if (!start_byte && utf16_pos >= utf16_offset) {
      start_byte = byte_pos;
    }
    if (start_byte && utf16_pos >= target_end) {
      end_byte = byte_pos;
      break;
    }

    const unsigned char lead = static_cast<unsigned char>(utf8[byte_pos]);
    std::size_t seq_len = 1;
    std::size_t utf16_units = 1;
    if ((lead & 0x80U) == 0U) {
      seq_len = 1;
      utf16_units = 1;
    } else if ((lead & 0xE0U) == 0xC0U) {
      seq_len = 2;
      utf16_units = 1;
    } else if ((lead & 0xF0U) == 0xE0U) {
      seq_len = 3;
      utf16_units = 1;
    } else if ((lead & 0xF8U) == 0xF0U) {
      seq_len = 4;
      utf16_units = 2; // Surrogate pair in UTF-16
    }

    if (byte_pos + seq_len > utf8.size()) {
      seq_len = utf8.size() - byte_pos;
    }
    byte_pos += seq_len;
    utf16_pos += utf16_units;
  }

  if (!start_byte) {
    return {utf8.size(), 0};
  }
  if (!end_byte) {
    end_byte = utf8.size();
  }
  const std::size_t len = (*end_byte >= *start_byte) ? (*end_byte - *start_byte) : 0;
  return {*start_byte, len};
}

/// Converts a Unicode code-point (character) offset and length into UTF-8 byte (offset, length).
inline std::pair<std::size_t, std::size_t> CodePointRangeToUtf8(
    std::string_view utf8, std::size_t cp_offset, std::size_t cp_length) noexcept {
  std::size_t cp_pos = 0;
  std::size_t byte_pos = 0;
  std::optional<std::size_t> start_byte;
  const std::size_t target_end = cp_offset + cp_length;
  std::optional<std::size_t> end_byte;

  while (byte_pos < utf8.size()) {
    if (!start_byte && cp_pos >= cp_offset) {
      start_byte = byte_pos;
    }
    if (start_byte && cp_pos >= target_end) {
      end_byte = byte_pos;
      break;
    }

    const unsigned char lead = static_cast<unsigned char>(utf8[byte_pos]);
    std::size_t seq_len = 1;
    if ((lead & 0x80U) == 0U) {
      seq_len = 1;
    } else if ((lead & 0xE0U) == 0xC0U) {
      seq_len = 2;
    } else if ((lead & 0xF0U) == 0xE0U) {
      seq_len = 3;
    } else if ((lead & 0xF8U) == 0xF0U) {
      seq_len = 4;
    }
    if (byte_pos + seq_len > utf8.size()) {
      seq_len = utf8.size() - byte_pos;
    }
    byte_pos += seq_len;
    ++cp_pos;
  }

  if (!start_byte) {
    return {utf8.size(), 0};
  }
  if (!end_byte) {
    end_byte = utf8.size();
  }
  return {*start_byte, *end_byte - *start_byte};
}

/// Piecewise linear mapping from normalized rate [0.25, 4.0] (1.0 = normal) to Apple's
/// [min_rate, default_rate, max_rate] AVSpeechUtterance range.
inline float MapNormalizedRateToPiecewise(
    float rate, float min_rate, float default_rate, float max_rate) noexcept {
  const float clamped = std::clamp(rate, kMinRate, kMaxRate);
  if (clamped <= 1.0F) {
    const float t = (clamped - kMinRate) / (1.0F - kMinRate);
    return min_rate + t * (default_rate - min_rate);
  }
  const float t = (clamped - 1.0F) / (kMaxRate - 1.0F);
  return default_rate + t * (max_rate - default_rate);
}

inline std::optional<SpeechError> ValidateRecognitionOptions(const RecognitionOptions& options) {
  if (options.locale && !IsValidBcp47Hint(*options.locale)) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "Invalid BCP-47 locale tag"};
  }
  if (options.max_alternatives == 0) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "max_alternatives must be at least 1"};
  }
  if (options.silence_timeout && *options.silence_timeout <= std::chrono::milliseconds::zero()) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "silence_timeout must be positive"};
  }
  return std::nullopt;
}

inline std::optional<SpeechError> ValidateUtteranceRequest(const UtteranceRequest& request) {
  if (request.text.empty()) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "Utterance text must not be empty"};
  }
  if (request.locale && !IsValidBcp47Hint(*request.locale)) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "Invalid BCP-47 locale tag"};
  }
  if (request.voice_id && request.voice_id->empty()) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "voice_id must not be empty when specified"};
  }
  if (!std::isfinite(request.rate) || request.rate < kMinRate || request.rate > kMaxRate) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "rate must be finite and within [0.25, 4.0]"};
  }
  if (!std::isfinite(request.pitch) || request.pitch < kMinPitch || request.pitch > kMaxPitch) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "pitch must be finite and within [0.5, 2.0]"};
  }
  if (!std::isfinite(request.volume) || request.volume < kMinVolume || request.volume > kMaxVolume) {
    return SpeechError{SpeechErrorCode::InvalidArgument, "volume must be finite and within [0.0, 1.0]"};
  }
  return std::nullopt;
}

} // namespace huxerui::speech::detail
