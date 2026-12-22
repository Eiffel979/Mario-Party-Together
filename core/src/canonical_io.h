// The value forms of the canonical ruleset encoding (ADR 0016, ruling D-2), shared by the encoder,
// the decoder and their tests. Handwritten and dependent on the standard library only.
//
//   bool      true | false
//   integer   optional '-', then 1-18 digits, no leading zero, no "-0"
//   string    '"' [a-z0-9_.]{1,max} '"'   (no escapes: content IDs, title IDs, option strings)
//   per-seat  '[' integer ',' integer ',' integer ',' integer ']'   (exactly kSeats entries)
//   strings   '[' string (',' string)* ']'   or '[]'
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpt::canonical_io {

inline constexpr std::size_t kSeats = 4;          // kMaxPlayers (ruling R-4)
inline constexpr std::size_t kMaxIntDigits = 18;  // fits int64 with room to spare
inline constexpr std::size_t kMaxIdChars = 128;   // content IDs
inline constexpr std::size_t kMaxOptionStringChars = 64;

using Seats = std::array<std::int64_t, kSeats>;

inline bool plain_char(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.'; }

// [a-z0-9_.]{1,max_chars}
inline bool plain_string(std::string_view s, std::size_t max_chars) {
  if (s.empty() || s.size() > max_chars) return false;
  for (char c : s)
    if (!plain_char(c)) return false;
  return true;
}

// An integer the encoding can carry: at most kMaxIntDigits digits.
inline bool int_in_range(std::int64_t v) {
  constexpr std::int64_t kMax = 999'999'999'999'999'999;
  return v >= -kMax && v <= kMax;
}

// Writes nothing and returns false for a value Reader::integer() would refuse.
inline bool write_int(std::string& out, std::int64_t v) {
  if (!int_in_range(v)) return false;
  out += std::to_string(v);
  return true;
}

inline void write_string(std::string& out, std::string_view s) {
  out += '"';
  out += s;
  out += '"';
}

// False if a value is out of range; `out` is then incomplete.
inline bool write_seats(std::string& out, const Seats& seats) {
  out += '[';
  for (std::size_t i = 0; i < seats.size(); ++i) {
    if (i > 0) out += ',';
    if (!write_int(out, seats[i])) return false;
  }
  out += ']';
  return true;
}

class Reader {
 public:
  explicit Reader(std::string_view in) : in_(in) {}

  bool eat(char c) {
    if (pos_ < in_.size() && in_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }
  bool peek(char c) const { return pos_ < in_.size() && in_[pos_] == c; }
  bool at_end() const { return pos_ == in_.size(); }

  std::optional<std::string> string(std::size_t max_chars) {
    if (!eat('"')) return std::nullopt;
    const std::size_t start = pos_;
    while (pos_ < in_.size() && in_[pos_] != '"') {
      if (!plain_char(in_[pos_]) || pos_ - start >= max_chars) return std::nullopt;
      ++pos_;
    }
    if (pos_ == start || !eat('"')) return std::nullopt;
    return std::string(in_.substr(start, pos_ - start - 1));
  }

  std::optional<std::int64_t> integer() {
    const bool negative = eat('-');
    const std::size_t start = pos_;
    std::int64_t v = 0;
    while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
      if (pos_ - start == kMaxIntDigits) return std::nullopt;
      v = v * 10 + (in_[pos_] - '0');
      ++pos_;
    }
    const std::size_t digits = pos_ - start;
    if (digits == 0 || (in_[start] == '0' && digits > 1)) return std::nullopt;
    if (negative && v == 0) return std::nullopt;  // "-0"
    return negative ? -v : v;
  }

  std::optional<bool> boolean() {
    if (in_.substr(pos_, 4) == "true") {
      pos_ += 4;
      return true;
    }
    if (in_.substr(pos_, 5) == "false") {
      pos_ += 5;
      return false;
    }
    return std::nullopt;
  }

  std::optional<Seats> seats() {
    if (!eat('[')) return std::nullopt;
    Seats out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
      if (i > 0 && !eat(',')) return std::nullopt;
      std::optional<std::int64_t> v = integer();
      if (!v) return std::nullopt;
      out[i] = *v;
    }
    if (!eat(']')) return std::nullopt;
    return out;
  }

  std::optional<std::vector<std::string>> strings(std::size_t max_chars) {
    if (!eat('[')) return std::nullopt;
    std::vector<std::string> out;
    if (eat(']')) return out;
    do {
      std::optional<std::string> s = string(max_chars);
      if (!s) return std::nullopt;
      out.push_back(std::move(*s));
    } while (eat(','));
    if (!eat(']')) return std::nullopt;
    return out;
  }

 private:
  std::string_view in_;
  std::size_t pos_ = 0;
};

}  // namespace mpt::canonical_io
