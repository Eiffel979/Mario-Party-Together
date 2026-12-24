#include "mpt/server/names.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "name_filter_json.h"  // server/data/name_filter.json, embedded by CMake

namespace mpt::server {

namespace {

struct Range {
  char32_t first, last;
};
struct CombiningClass {
  char32_t first, last;
  std::uint8_t ccc;
};
// Where a character's full canonical and compatibility decompositions are in kPool (length 0: none).
struct Decomposition {
  char32_t cp;
  std::uint16_t nfd, nfd_len, nfkd, nfkd_len;
};
struct Composition {
  char32_t first, second, composed;
};

#include "unicode_data.inc"

constexpr char32_t kSBase = 0xAC00, kLBase = 0x1100, kVBase = 0x1161, kTBase = 0x11A7;
constexpr char32_t kLCount = 19, kVCount = 21, kTCount = 28, kSCount = kLCount * kVCount * kTCount;

// The entry of a table sorted by [first, last] that holds cp, or nullptr.
template <typename Table>
const typename Table::value_type* findRange(const Table& table, char32_t cp) {
  const auto it = std::lower_bound(table.begin(), table.end(), cp, [](const auto& r, char32_t c) { return r.last < c; });
  return it != table.end() && it->first <= cp ? &*it : nullptr;
}

std::uint8_t combiningClass(char32_t cp) {
  const auto* c = findRange(kCombining, cp);
  return c != nullptr ? c->ccc : std::uint8_t{0};
}

std::u32string decode(std::string_view s) {
  std::u32string out;
  for (std::size_t i = 0; i < s.size();) {
    const auto b = static_cast<unsigned char>(s[i]);
    const std::size_t len = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
    char32_t cp = len == 1 ? b : static_cast<char32_t>(b & (0x7F >> len));
    for (std::size_t k = 1; k < len && i + k < s.size(); ++k) {
      cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    }
    out += cp;
    i += len;
  }
  return out;
}

std::string encode(std::u32string_view s) {
  std::string out;
  const auto put = [&out](char32_t v) { out += static_cast<char>(static_cast<unsigned char>(v)); };
  for (char32_t c : s) {
    if (c < 0x80) {
      put(c);
    } else if (c < 0x800) {
      put(0xC0 | (c >> 6));
      put(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      put(0xE0 | (c >> 12));
      put(0x80 | ((c >> 6) & 0x3F));
      put(0x80 | (c & 0x3F));
    } else {
      put(0xF0 | (c >> 18));
      put(0x80 | ((c >> 12) & 0x3F));
      put(0x80 | ((c >> 6) & 0x3F));
      put(0x80 | (c & 0x3F));
    }
  }
  return out;
}

std::u32string decompose(std::u32string_view s, bool compat) {
  std::u32string out;
  for (char32_t c : s) {
    if (c >= kSBase && c < kSBase + kSCount) {
      const char32_t i = c - kSBase;
      out += kLBase + i / (kVCount * kTCount);
      out += kVBase + (i % (kVCount * kTCount)) / kTCount;
      if (i % kTCount != 0) out += kTBase + i % kTCount;
      continue;
    }
    const auto it = std::lower_bound(kDecompositions.begin(), kDecompositions.end(), c,
                                     [](const Decomposition& d, char32_t v) { return d.cp < v; });
    const std::size_t len = it != kDecompositions.end() && it->cp == c ? (compat ? it->nfkd_len : it->nfd_len) : 0;
    if (len == 0) {
      out += c;
    } else {
      const std::size_t at = compat ? it->nfkd : it->nfd;
      out.append(kPool.data() + at, len);
    }
  }
  // Canonical ordering: a stable sort of each run of combining marks by class.
  for (std::size_t i = 0; i < out.size();) {
    if (combiningClass(out[i]) == 0) {
      ++i;
      continue;
    }
    std::size_t e = i;
    while (e < out.size() && combiningClass(out[e]) != 0) ++e;
    std::stable_sort(out.begin() + static_cast<std::ptrdiff_t>(i), out.begin() + static_cast<std::ptrdiff_t>(e),
                     [](char32_t a, char32_t b) { return combiningClass(a) < combiningClass(b); });
    i = e;
  }
  return out;
}

char32_t composePair(char32_t a, char32_t b) {
  if (a >= kLBase && a < kLBase + kLCount && b >= kVBase && b < kVBase + kVCount) {
    return kSBase + ((a - kLBase) * kVCount + (b - kVBase)) * kTCount;
  }
  if (a >= kSBase && a < kSBase + kSCount && (a - kSBase) % kTCount == 0 && b > kTBase && b < kTBase + kTCount) {
    return a + (b - kTBase);
  }
  const auto it = std::lower_bound(kCompositions.begin(), kCompositions.end(), std::pair{a, b},
                                   [](const Composition& c, const auto& p) { return std::pair{c.first, c.second} < p; });
  return it != kCompositions.end() && it->first == a && it->second == b ? it->composed : U'\0';
}

std::u32string nfc(std::u32string_view s) {
  const std::u32string d = decompose(s, false);
  std::u32string out;
  std::size_t starter = std::u32string::npos;
  std::uint8_t last = 0;  // class of the last character kept after the starter
  for (char32_t c : d) {
    const std::uint8_t ccc = combiningClass(c);
    if (starter != std::u32string::npos) {
      const bool adjacent = starter + 1 == out.size();
      if (adjacent || (last != 0 && last < ccc)) {
        if (const char32_t p = composePair(out[starter], c); p != 0) {
          out[starter] = p;
          continue;
        }
      }
    }
    if (ccc == 0) starter = out.size();
    last = ccc;
    out += c;
  }
  return out;
}

struct Filter {
  std::vector<std::string> anywhere, word;
  std::map<char32_t, std::vector<std::string>> lookalikes;
};

const Filter& filter() {
  static const Filter f = [] {
    const auto j = nlohmann::json::parse(std::begin(kNameFilterJson), std::end(kNameFilterJson));
    Filter out;
    j.at("anywhere").get_to(out.anywhere);
    j.at("word").get_to(out.word);
    for (const auto& [from, to] : j.at("lookalikes").items()) {
      out.lookalikes[decode(from).at(0)] = to.get<std::vector<std::string>>();
    }
    return out;
  }();
  return f;
}

struct Word {
  std::string text;
  bool letters = false;  // holds a real letter, not only look-alikes ("455" is a number)
};

bool blockedAs(const std::u32string& chars, std::size_t choice) {
  const Filter& f = filter();
  std::vector<Word> words(1);
  for (char32_t c : chars) {
    Word& word = words.back();
    const char32_t lower = c >= U'A' && c <= U'Z' ? c + 32 : c;
    const auto like = f.lookalikes.find(c);
    if (lower >= U'a' && lower <= U'z') {
      word.text += static_cast<char>(lower);
      word.letters = true;
    } else if (like != f.lookalikes.end()) {
      word.text += like->second[std::min(choice, like->second.size() - 1)];
      if (c > 0x7F) word.letters = true;
    } else if (c < 0x300 || c > 0x36F) {  // combining marks disappear, the rest separates
      if (!word.text.empty()) words.emplace_back();
    }
  }
  Word joined;
  for (const Word& w : words) {
    joined.text += w.text;
    joined.letters = joined.letters || w.letters;
  }
  if (std::any_of(f.anywhere.begin(), f.anywhere.end(),
                  [&](const std::string& b) { return joined.text.find(b) != std::string::npos; })) {
    return true;
  }
  words.push_back(joined);
  return std::any_of(words.begin(), words.end(), [&](const Word& w) {
    return w.letters && std::find(f.word.begin(), f.word.end(), w.text) != f.word.end();
  });
}

// General_Category Zs.
bool isSpace(char32_t c) {
  return c == 0x20 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F ||
         c == 0x3000;
}

}  // namespace

std::string toNfc(std::string_view utf8) { return encode(nfc(decode(utf8))); }
std::string toNfkd(std::string_view utf8) { return encode(decompose(decode(utf8), true)); }

std::optional<std::string> cleanName(std::string_view utf8, std::size_t max) {
  const std::u32string raw = decode(utf8);
  if (std::any_of(raw.begin(), raw.end(), [](char32_t c) { return findRange(kRefused, c) != nullptr; })) {
    return std::nullopt;
  }
  const std::u32string name = nfc(raw);
  std::size_t from = 0;
  std::size_t to = name.size();
  while (from < to && isSpace(name[from])) ++from;
  while (to > from && isSpace(name[to - 1])) --to;
  if (to == from || to - from > max) return std::nullopt;
  return encode(std::u32string_view(name).substr(from, to - from));
}

bool isBlocked(std::string_view utf8) {
  const std::u32string chars = decompose(decode(utf8), true);
  return blockedAs(chars, 0) || blockedAs(chars, 1);
}

}  // namespace mpt::server
