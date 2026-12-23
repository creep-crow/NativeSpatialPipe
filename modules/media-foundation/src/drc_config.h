// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../include/nsp_decoder.h"
#include <cstdint>
#include <string_view>

template <typename CharT>
inline uint32_t resolveDrcMode(bool applyDrcFlag,
                               std::basic_string_view<CharT> rawMode) {
  auto isSpace = [](CharT c) {
    return c == CharT(' ') || c == CharT('\t') || c == CharT('\r') ||
           c == CharT('\n');
  };
  while (!rawMode.empty() && isSpace(rawMode.front()))
    rawMode.remove_prefix(1);
  while (!rawMode.empty() && isSpace(rawMode.back()))
    rawMode.remove_suffix(1);
  auto equalsIgnoreCase = [](std::basic_string_view<CharT> s,
                             const char *literal) {
    size_t i = 0;
    for (; literal[i] != '\0'; i++) {
      if (i >= s.size())
        return false;
      CharT c = s[i];
      if (c >= CharT('A') && c <= CharT('Z'))
        c = CharT(c + (CharT('a') - CharT('A')));
      if (c != CharT(literal[i]))
        return false;
    }
    return i == s.size();
  };
  if (equalsIgnoreCase(rawMode, "off"))
    return NSP_DRC_MODE_OFF;
  if (equalsIgnoreCase(rawMode, "standard"))
    return NSP_DRC_MODE_STANDARD;
  if (equalsIgnoreCase(rawMode, "heavy"))
    return NSP_DRC_MODE_HEAVY;
  return applyDrcFlag ? NSP_DRC_MODE_STANDARD : NSP_DRC_MODE_OFF;
}

inline uint32_t resolveDrcMode(bool applyDrcFlag, const wchar_t *rawMode) {
  return resolveDrcMode(
      applyDrcFlag,
      rawMode ? std::wstring_view(rawMode) : std::wstring_view{});
}

inline uint32_t resolveDrcMode(bool applyDrcFlag, const char *rawMode) {
  return resolveDrcMode(applyDrcFlag,
                        rawMode ? std::string_view(rawMode)
                                : std::string_view{});
}

inline bool isDrcEnabled(uint32_t drcMode) {
  return drcMode != NSP_DRC_MODE_OFF;
}
