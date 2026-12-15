#pragma once

#include <algorithm>
#include <cctype>
#include <string_view>
#include <utility>

namespace qui::canvas::text_boundary {

enum class CharacterClass {
  Whitespace,
  Word,
  Punctuation,
};

inline size_t previous_codepoint(std::string_view text, size_t at) {
  at = std::min(at, text.size());
  if (at == 0)
    return 0;
  --at;
  while (at > 0 &&
         (static_cast<unsigned char>(text[at]) & 0xc0u) == 0x80u)
    --at;
  return at;
}

inline size_t next_codepoint(std::string_view text, size_t at) {
  if (at >= text.size())
    return text.size();
  ++at;
  while (at < text.size() &&
         (static_cast<unsigned char>(text[at]) & 0xc0u) == 0x80u)
    ++at;
  return at;
}

inline CharacterClass character_class(std::string_view text, size_t at) {
  if (at >= text.size())
    return CharacterClass::Whitespace;

  const unsigned char character = static_cast<unsigned char>(text[at]);
  if (character >= 0x80u || std::isalnum(character) || character == '_')
    return CharacterClass::Word;
  if (std::isspace(character))
    return CharacterClass::Whitespace;
  return CharacterClass::Punctuation;
}

inline size_t previous_word_boundary(std::string_view text, size_t at) {
  at = std::min(at, text.size());

  while (at > 0) {
    const size_t previous = previous_codepoint(text, at);
    if (character_class(text, previous) != CharacterClass::Whitespace)
      break;
    at = previous;
  }
  if (at == 0)
    return 0;

  const CharacterClass target =
      character_class(text, previous_codepoint(text, at));
  while (at > 0) {
    const size_t previous = previous_codepoint(text, at);
    if (character_class(text, previous) != target)
      break;
    at = previous;
  }
  return at;
}

inline size_t next_word_boundary(std::string_view text, size_t at) {
  at = std::min(at, text.size());
  while (at < text.size() &&
         character_class(text, at) == CharacterClass::Whitespace)
    at = next_codepoint(text, at);
  if (at == text.size())
    return at;

  const CharacterClass target = character_class(text, at);
  while (at < text.size() && character_class(text, at) == target)
    at = next_codepoint(text, at);
  return at;
}

inline std::pair<size_t, size_t> word_bounds_at(std::string_view text,
                                                size_t at) {
  if (text.empty())
    return {0, 0};

  at = std::min(at, text.size());
  if (at == text.size())
    at = previous_codepoint(text, at);
  while (at > 0 &&
         (static_cast<unsigned char>(text[at]) & 0xc0u) == 0x80u)
    --at;

  const CharacterClass target = character_class(text, at);
  size_t start = at;
  while (start > 0) {
    const size_t previous = previous_codepoint(text, start);
    if (character_class(text, previous) != target)
      break;
    start = previous;
  }

  size_t end = next_codepoint(text, at);
  while (end < text.size() && character_class(text, end) == target)
    end = next_codepoint(text, end);
  return {start, end};
}

}  // namespace qui::canvas::text_boundary
