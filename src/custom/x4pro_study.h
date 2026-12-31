#pragma once

// Pure text helpers for vocabulary-in-context and the finish-by goal. No
// hardware or SD access, so they can be checked on a PC.

#include <cstddef>
#include <cstdint>
#include <string>

namespace x4study {

inline char lowerAscii(const char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

inline std::string lowered(std::string s) {
  for (char& c : s) c = lowerAscii(c);
  return s;
}

// Strips the punctuation a text selection tends to drag along ("up?" -> "up").
inline std::string trimTerm(const std::string& in) {
  size_t a = 0;
  size_t b = in.size();
  const auto junk = [](const std::string& s, const size_t i, size_t& len) {
    const auto c = static_cast<unsigned char>(s[i]);
    len = 1;
    if (c < 0x80) return !((c >= '0' && c <= '9') || (lowerAscii(s[i]) >= 'a' && lowerAscii(s[i]) <= 'z'));
    if (c == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80) {
      len = 3;
      return true;
    }
    return false;
  };
  size_t len = 1;
  while (a < b && junk(in, a, len)) a += len;
  while (b > a) {
    if (b >= a + 3 && junk(in, b - 3, len) && len == 3) {
      b -= 3;
    } else if (static_cast<unsigned char>(in[b - 1]) < 0x80 && junk(in, b - 1, len)) {
      --b;
    } else {
      break;
    }
  }
  return a < b ? in.substr(a, b - a) : std::string();
}

// True when the bytes next to a match belong to another word. U+2000 punctuation
// (curly quotes, dashes, ellipsis) does not.
inline bool letterBefore(const std::string& s, const size_t pos) {
  if (pos == 0) return false;
  const auto c = static_cast<unsigned char>(s[pos - 1]);
  if (c >= 0x80) {
    return !(pos >= 3 && static_cast<unsigned char>(s[pos - 3]) == 0xE2 &&
             static_cast<unsigned char>(s[pos - 2]) == 0x80);
  }
  return (c >= '0' && c <= '9') || (lowerAscii(s[pos - 1]) >= 'a' && lowerAscii(s[pos - 1]) <= 'z');
}

inline bool letterAfter(const std::string& s, const size_t pos) {
  if (pos >= s.size()) return false;
  const auto c = static_cast<unsigned char>(s[pos]);
  if (c >= 0x80) {
    return !(c == 0xE2 && pos + 1 < s.size() && static_cast<unsigned char>(s[pos + 1]) == 0x80);
  }
  return (c >= '0' && c <= '9') || (lowerAscii(s[pos]) >= 'a' && lowerAscii(s[pos]) <= 'z');
}

// Whole-word, ASCII case-insensitive search.
inline size_t findWord(const std::string& text, const std::string& term, size_t from = 0) {
  if (term.empty()) return std::string::npos;
  const std::string hay = lowered(text);
  const std::string needle = lowered(term);
  for (size_t p = hay.find(needle, from); p != std::string::npos; p = hay.find(needle, p + 1)) {
    if (!letterBefore(text, p) && !letterAfter(text, p + needle.size())) return p;
  }
  return std::string::npos;
}

// Length of a sentence terminator (and any closing quote) starting at i, else 0.
inline size_t terminatorAt(const std::string& s, const size_t i) {
  size_t n = 0;
  const char c = s[i];
  if (c == '.' || c == '!' || c == '?') {
    n = 1;
  } else if (s.compare(i, 3, "\xE2\x80\xA6") == 0) {
    n = 3;
  } else {
    return 0;
  }
  if (i + n < s.size() && (s[i + n] == '"' || s[i + n] == '\'' || s[i + n] == ')')) {
    ++n;
  } else if (s.compare(i + n, 3, "\xE2\x80\x9D") == 0 || s.compare(i + n, 3, "\xE2\x80\x99") == 0) {
    n += 3;
  }
  // "3.14" and "e.g" are not sentence ends.
  return (i + n >= s.size() || s[i + n] == ' ') ? n : 0;
}

// The sentence of `text` that holds `term`, cut to about maxBytes. Empty if the term is absent.
inline std::string sentenceAround(const std::string& text, const std::string& term, const size_t maxBytes = 220) {
  const size_t hit = findWord(text, term);
  if (hit == std::string::npos) return {};
  size_t start = 0;
  size_t end = text.size();
  for (size_t i = 0; i < text.size();) {
    const size_t n = terminatorAt(text, i);
    if (n == 0) {
      ++i;
      continue;
    }
    if (i + n <= hit) {
      start = i + n;
    } else if (i >= hit + term.size()) {
      end = i + n;
      break;
    }
    i += n;
  }
  while (start < end && text[start] == ' ') ++start;
  bool cutHead = false;
  bool cutTail = false;
  if (end - start > maxBytes) {
    // Keep the term in the middle of the window and cut only at spaces.
    const size_t half = maxBytes > term.size() ? (maxBytes - term.size()) / 2 : 0;
    size_t a = hit > start + half ? hit - half : start;
    size_t b = a + maxBytes < end ? a + maxBytes : end;
    if (a > start) {
      const size_t sp = text.find(' ', a);
      if (sp != std::string::npos && sp < hit)
        a = sp + 1;
      else
        a = hit;
      cutHead = true;
    }
    if (b < end) {
      const size_t sp = text.rfind(' ', b);
      b = (sp != std::string::npos && sp >= hit + term.size()) ? sp : hit + term.size();
      cutTail = true;
    }
    start = a;
    end = b;
  }
  std::string out = text.substr(start, end - start);
  if (cutHead) out = "\xE2\x80\xA6 " + out;
  if (cutTail) out += " \xE2\x80\xA6";
  return out;
}

// The sentence with every occurrence of the term blanked. Empty if nothing matched.
inline std::string blankOut(const std::string& sentence, const std::string& term) {
  std::string out;
  size_t copied = 0;
  for (size_t p = findWord(sentence, term); p != std::string::npos; p = findWord(sentence, term, p + term.size())) {
    out.append(sentence, copied, p - copied);
    out += "_____";
    copied = p + term.size();
  }
  if (copied == 0) return {};
  out.append(sentence, copied, std::string::npos);
  return out;
}

// Appends one reader line to the running page text, mending end-of-line hyphenation.
inline void appendWord(std::string& page, const std::string& word, const bool startsLine) {
  if (word.empty()) return;
  const bool lowerStart = word[0] >= 'a' && word[0] <= 'z';
  if (startsLine && lowerStart && page.size() > 1 && page.back() == '-' && letterBefore(page, page.size() - 1)) {
    page.pop_back();
  } else if (!page.empty()) {
    const char c = word[0];
    if (c != ',' && c != '.' && c != ';' && c != ':' && c != '!' && c != '?') page.push_back(' ');
  }
  page += word;
}

// Percent of the book still to be read today to finish by dueDay (inclusive).
inline int dailyTarget(const int startPct, const uint32_t today, const uint32_t dueDay) {
  if (today > dueDay) return 100 - startPct;
  const int days = static_cast<int>(dueDay - today) + 1;
  const int left = 100 - startPct;
  return left <= 0 ? 0 : (left + days - 1) / days;
}

}  // namespace x4study
