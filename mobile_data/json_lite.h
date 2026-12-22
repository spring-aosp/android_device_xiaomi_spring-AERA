/*
 * Copyright (C) 2026 AERA Recovery Project contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Just enough JSON for the provider's socket protocol: one flat object whose
 * values are strings or plain numbers. Anything else is refused, so a
 * malformed command can never be half understood.
 */
#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace aera::json {

inline void SkipSpace(const std::string &s, size_t *i) {
  while (*i < s.size() && (s[*i] == ' ' || s[*i] == '\t' || s[*i] == '\n' || s[*i] == '\r')) (*i)++;
}

// Reads a quoted string with the simple escapes. \u escapes are not accepted.
inline bool ReadString(const std::string &s, size_t *i, std::string *out) {
  if (*i >= s.size() || s[*i] != '"') return false;
  (*i)++;
  out->clear();
  while (*i < s.size()) {
    const char c = s[(*i)++];
    if (c == '"') return true;
    if (static_cast<unsigned char>(c) < 0x20) return false;
    if (c != '\\') {
      out->push_back(c);
      continue;
    }
    if (*i >= s.size()) return false;
    const char e = s[(*i)++];
    switch (e) {
      case '"': case '\\': case '/': out->push_back(e); break;
      case 'n': out->push_back('\n'); break;
      case 't': out->push_back('\t'); break;
      case 'r': out->push_back('\r'); break;
      default: return false;
    }
  }
  return false;
}

// {"key":"text","number":12,"flag":true}  ->  every value as its text
inline bool ParseFlat(const std::string &text, std::map<std::string, std::string> *out) {
  out->clear();
  size_t i = 0;
  SkipSpace(text, &i);
  if (i >= text.size() || text[i] != '{') return false;
  i++;
  SkipSpace(text, &i);
  if (i < text.size() && text[i] == '}') return (++i, SkipSpace(text, &i), i == text.size());
  for (;;) {
    SkipSpace(text, &i);
    std::string key, value;
    if (!ReadString(text, &i, &key)) return false;
    SkipSpace(text, &i);
    if (i >= text.size() || text[i] != ':') return false;
    i++;
    SkipSpace(text, &i);
    if (i < text.size() && text[i] == '"') {
      if (!ReadString(text, &i, &value)) return false;
    } else {
      const size_t start = i;
      while (i < text.size() && (text[i] == '-' || text[i] == '.' || (text[i] >= '0' && text[i] <= '9') ||
                                 (text[i] >= 'a' && text[i] <= 'z')))
        i++;
      if (i == start) return false;
      value = text.substr(start, i - start);
    }
    (*out)[key] = value;
    SkipSpace(text, &i);
    if (i >= text.size()) return false;
    if (text[i] == ',') {
      i++;
      continue;
    }
    if (text[i] == '}') {
      i++;
      SkipSpace(text, &i);
      return i == text.size();
    }
    return false;
  }
}

inline std::string Escape(const std::string &s) {
  std::string out;
  for (const char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) out += ' ';
        else out.push_back(c);
    }
  }
  return out;
}

}  // namespace aera::json
