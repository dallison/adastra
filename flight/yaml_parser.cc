// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#include "flight/yaml_parser.h"

#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#if !defined(ADASTRA_USE_PHASER)
#include <google/protobuf/descriptor.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace adastra::flight {

namespace {

struct Line {
  int number; // 1-based
  std::string text;
};

bool IsHorizontalSpace(char c) { return c == ' ' || c == '\t'; }

std::string TrimRight(absl::string_view s) {
  while (!s.empty() && IsHorizontalSpace(s.back())) {
    s.remove_suffix(1);
  }
  return std::string(s);
}

// Strip a trailing # comment from an unquoted scalar (only when # is at start
// or preceded by horizontal whitespace).
std::string StripInlineComment(absl::string_view s) {
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '#' && (i == 0 || IsHorizontalSpace(s[i - 1]))) {
      return TrimRight(s.substr(0, i));
    }
  }
  return TrimRight(s);
}

bool IsNullLiteral(absl::string_view s) {
  return s == "null" || s == "Null" || s == "NULL" || s == "~";
}

bool IsDocMarker(absl::string_view s, absl::string_view marker) {
  if (s.size() < marker.size() || s.substr(0, marker.size()) != marker) {
    return false;
  }
  if (s.size() == marker.size()) {
    return true;
  }
  char next = s[marker.size()];
  return IsHorizontalSpace(next) || next == '#';
}

absl::StatusOr<std::string> ParseDoubleQuoted(absl::string_view s, size_t *pos,
                                              int line) {
  if (*pos >= s.size() || s[*pos] != '"') {
    return absl::InvalidArgumentError(
        absl::StrFormat("Line %d: expected '\"'", line));
  }
  ++(*pos);
  std::string out;
  while (*pos < s.size()) {
    char c = s[(*pos)++];
    if (c == '"') {
      return out;
    }
    if (c == '\\') {
      if (*pos >= s.size()) {
        return absl::InvalidArgumentError(
            absl::StrFormat("Line %d: unterminated escape sequence", line));
      }
      char esc = s[(*pos)++];
      switch (esc) {
      case '"':
        out.push_back('"');
        break;
      case '\\':
        out.push_back('\\');
        break;
      case '/':
        out.push_back('/');
        break;
      case 'n':
        out.push_back('\n');
        break;
      case 'r':
        out.push_back('\r');
        break;
      case 't':
        out.push_back('\t');
        break;
      case 'b':
        out.push_back('\b');
        break;
      case 'f':
        out.push_back('\f');
        break;
      case '0':
        out.push_back('\0');
        break;
      case 'x': {
        if (*pos + 2 > s.size()) {
          return absl::InvalidArgumentError(
              absl::StrFormat("Line %d: invalid \\x escape", line));
        }
        unsigned int val = 0;
        for (int i = 0; i < 2; ++i) {
          char h = s[(*pos)++];
          val <<= 4;
          if (h >= '0' && h <= '9') {
            val |= (h - '0');
          } else if (h >= 'a' && h <= 'f') {
            val |= (h - 'a' + 10);
          } else if (h >= 'A' && h <= 'F') {
            val |= (h - 'A' + 10);
          } else {
            return absl::InvalidArgumentError(
                absl::StrFormat("Line %d: invalid hex digit in \\x escape", line));
          }
        }
        out.push_back(static_cast<char>(val));
        break;
      }
      default:
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unknown escape sequence '\\%c'", line, esc));
      }
    } else {
      out.push_back(c);
    }
  }
  return absl::InvalidArgumentError(
      absl::StrFormat("Line %d: unterminated double-quoted string", line));
}

absl::StatusOr<std::string> ParseSingleQuoted(absl::string_view s, size_t *pos,
                                              int line) {
  if (*pos >= s.size() || s[*pos] != '\'') {
    return absl::InvalidArgumentError(
        absl::StrFormat("Line %d: expected '''", line));
  }
  ++(*pos);
  std::string out;
  while (*pos < s.size()) {
    char c = s[(*pos)++];
    if (c == '\'') {
      if (*pos < s.size() && s[*pos] == '\'') {
        out.push_back('\'');
        ++(*pos);
      } else {
        return out;
      }
    } else {
      out.push_back(c);
    }
  }
  return absl::InvalidArgumentError(
      absl::StrFormat("Line %d: unterminated single-quoted string", line));
}

// Find the ':' that separates a mapping key from its value on a single line.
// Returns std::string::npos if this line does not start with a mapping key.
size_t FindMappingColon(absl::string_view s) {
  if (s.empty()) {
    return std::string::npos;
  }
  if (s[0] == '"') {
    size_t i = 1;
    while (i < s.size()) {
      if (s[i] == '\\') {
        i += 2;
        continue;
      }
      if (s[i] == '"') {
        ++i;
        while (i < s.size() && IsHorizontalSpace(s[i])) {
          ++i;
        }
        if (i < s.size() && s[i] == ':' &&
            (i + 1 == s.size() || IsHorizontalSpace(s[i + 1]))) {
          return i;
        }
        return std::string::npos;
      }
      ++i;
    }
    return std::string::npos;
  }
  if (s[0] == '\'') {
    size_t i = 1;
    while (i < s.size()) {
      if (s[i] == '\'') {
        if (i + 1 < s.size() && s[i + 1] == '\'') {
          i += 2;
          continue;
        }
        ++i;
        while (i < s.size() && IsHorizontalSpace(s[i])) {
          ++i;
        }
        if (i < s.size() && s[i] == ':' &&
            (i + 1 == s.size() || IsHorizontalSpace(s[i + 1]))) {
          return i;
        }
        return std::string::npos;
      }
      ++i;
    }
    return std::string::npos;
  }
  // Unquoted key: scan until ':' followed by EOL or horizontal space.
  // Stop if we hit a comment '# ' or flow indicator at start.
  if (s[0] == '[' || s[0] == '{' || s[0] == '#') {
    return std::string::npos;
  }
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '#' && i > 0 && IsHorizontalSpace(s[i - 1])) {
      return std::string::npos;
    }
    if (s[i] == ':' && (i + 1 == s.size() || IsHorizontalSpace(s[i + 1]))) {
      return i;
    }
  }
  return std::string::npos;
}

// Recursion in the block and flow parsers is bounded so that a pathological
// config fails with an error instead of overflowing the stack.  Real flight
// configs nest only a few levels deep.
constexpr int kMaxYamlDepth = 256;

struct DepthGuard {
  int *depth;
  ~DepthGuard() { --(*depth); }
};

class YamlParser {
public:
  explicit YamlParser(absl::string_view input) {
    size_t start = 0;
    int line_num = 1;
    while (start < input.size()) {
      size_t nl = input.find('\n', start);
      absl::string_view raw = (nl == absl::string_view::npos)
                                  ? input.substr(start)
                                  : input.substr(start, nl - start);
      if (!raw.empty() && raw.back() == '\r') {
        raw.remove_suffix(1);
      }
      lines_.push_back({line_num++, std::string(raw)});
      if (nl == absl::string_view::npos) {
        break;
      }
      start = nl + 1;
    }
  }

  absl::StatusOr<YamlNode> Parse() {
    if (absl::Status st = SkipIgnorable(); !st.ok()) {
      return st;
    }
    if (idx_ >= lines_.size()) {
      return YamlNode{};
    }
    // Optional document start marker.
    if (IsDocMarker(lines_[idx_].text, "---")) {
      ++idx_;
      if (absl::Status st = SkipIgnorable(); !st.ok()) {
        return st;
      }
      if (idx_ >= lines_.size()) {
        return YamlNode{};
      }
    }
    if (IsDocMarker(lines_[idx_].text, "...")) {
      return YamlNode{};
    }

    absl::StatusOr<int> indent = LineIndent(idx_);
    if (!indent.ok()) {
      return indent.status();
    }
    absl::StatusOr<YamlNode> root = ParseBlock(*indent);
    if (!root.ok()) {
      return root.status();
    }

    if (absl::Status st = SkipIgnorable(); !st.ok()) {
      return st;
    }
    if (idx_ < lines_.size() && !IsDocMarker(lines_[idx_].text, "...")) {
      return absl::InvalidArgumentError(
          absl::StrFormat("Line %d: unexpected trailing content",
                          lines_[idx_].number));
    }
    return root;
  }

private:
  // Compute indentation (number of leading spaces). Rejects leading tabs.
  absl::StatusOr<int> LineIndent(size_t line_idx) const {
    const std::string &t = lines_[line_idx].text;
    int indent = 0;
    while (indent < static_cast<int>(t.size()) && t[indent] == ' ') {
      ++indent;
    }
    if (indent < static_cast<int>(t.size()) && t[indent] == '\t') {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: tabs are not allowed for indentation",
          lines_[line_idx].number));
    }
    return indent;
  }

  bool IsBlankOrComment(size_t line_idx) const {
    const std::string &t = lines_[line_idx].text;
    size_t i = 0;
    while (i < t.size() && IsHorizontalSpace(t[i])) {
      ++i;
    }
    return i == t.size() || t[i] == '#';
  }

  absl::Status SkipIgnorable() {
    while (idx_ < lines_.size() && IsBlankOrComment(idx_)) {
      ++idx_;
    }
    return absl::OkStatus();
  }

  bool IsSequenceItemAt(const std::string &t, int col) const {
    if (col >= static_cast<int>(t.size()) || t[col] != '-') {
      return false;
    }
    return col + 1 == static_cast<int>(t.size()) ||
           IsHorizontalSpace(t[col + 1]);
  }

  absl::StatusOr<YamlNode> ParseBlock(int min_indent) {
    if (depth_ >= kMaxYamlDepth) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: YAML nesting is too deep",
          idx_ < lines_.size() ? lines_[idx_].number : 1));
    }
    ++depth_;
    DepthGuard depth_guard{&depth_};

    if (absl::Status st = SkipIgnorable(); !st.ok()) {
      return st;
    }
    if (idx_ >= lines_.size() || IsDocMarker(lines_[idx_].text, "...")) {
      return YamlNode{};
    }
    absl::StatusOr<int> indent = LineIndent(idx_);
    if (!indent.ok()) {
      return indent.status();
    }
    if (*indent < min_indent) {
      return YamlNode{};
    }

    const std::string &t = lines_[idx_].text;
    absl::string_view rest = absl::string_view(t).substr(*indent);
    if (IsSequenceItemAt(t, *indent)) {
      return ParseBlockSequence(*indent);
    }
    if (!rest.empty() && (rest[0] == '[' || rest[0] == '{')) {
      return ParseFlowFromCurrentLine(*indent);
    }
    if (FindMappingColon(rest) != std::string::npos) {
      return ParseBlockMapping(*indent);
    }
    if (!rest.empty() && (rest[0] == '|' || rest[0] == '>')) {
      int line_num = lines_[idx_].number;
      ++idx_;
      return ParseBlockScalar(rest, *indent - 1, line_num);
    }
    int line_num = lines_[idx_].number;
    ++idx_;
    return ParseInlineScalar(rest, line_num);
  }

  absl::StatusOr<YamlNode> ParseBlockSequence(int seq_indent) {
    if (depth_ >= kMaxYamlDepth) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: YAML nesting is too deep",
          idx_ < lines_.size() ? lines_[idx_].number : 1));
    }
    ++depth_;
    DepthGuard depth_guard{&depth_};

    YamlNode seq;
    seq.type = YamlNode::Type::kSequence;
    seq.line = lines_[idx_].number;

    while (true) {
      if (absl::Status st = SkipIgnorable(); !st.ok()) {
        return st;
      }
      if (idx_ >= lines_.size() || IsDocMarker(lines_[idx_].text, "...")) {
        break;
      }
      absl::StatusOr<int> indent = LineIndent(idx_);
      if (!indent.ok()) {
        return indent.status();
      }
      if (*indent != seq_indent || !IsSequenceItemAt(lines_[idx_].text, *indent)) {
        break;
      }

      const std::string &t = lines_[idx_].text;
      int line_num = lines_[idx_].number;
      int after_dash = seq_indent + 1;
      while (after_dash < static_cast<int>(t.size()) &&
             t[after_dash] == ' ') {
        ++after_dash;
      }

      if (after_dash >= static_cast<int>(t.size()) || t[after_dash] == '#') {
        // Value is on subsequent lines.
        ++idx_;
        if (absl::Status st = SkipIgnorable(); !st.ok()) {
          return st;
        }
        if (idx_ >= lines_.size() || IsDocMarker(lines_[idx_].text, "...")) {
          YamlNode null_node;
          null_node.line = line_num;
          seq.sequence.push_back(std::move(null_node));
          continue;
        }
        absl::StatusOr<int> next_indent = LineIndent(idx_);
        if (!next_indent.ok()) {
          return next_indent.status();
        }
        if (*next_indent > seq_indent) {
          absl::StatusOr<YamlNode> item = ParseBlock(*next_indent);
          if (!item.ok()) {
            return item.status();
          }
          seq.sequence.push_back(std::move(*item));
        } else {
          YamlNode null_node;
          null_node.line = line_num;
          seq.sequence.push_back(std::move(null_node));
        }
        continue;
      }

      // Content starts on the same line at column `after_dash`.
      absl::string_view rest = absl::string_view(t).substr(after_dash);
      if (IsSequenceItemAt(t, after_dash)) {
        // Compact nested sequence on the same line: "- - foo".
        // Replace the leading "- " with spaces conceptually by parsing this
        // line's remainder as a sequence item at `after_dash`.
        absl::StatusOr<YamlNode> item =
            ParseCompactNestedSequence(after_dash);
        if (!item.ok()) {
          return item.status();
        }
        seq.sequence.push_back(std::move(*item));
      } else if (rest[0] == '[' || rest[0] == '{') {
        absl::StatusOr<YamlNode> item = ParseFlowFromCurrentLine(after_dash);
        if (!item.ok()) {
          return item.status();
        }
        seq.sequence.push_back(std::move(*item));
      } else if (FindMappingColon(rest) != std::string::npos) {
        absl::StatusOr<YamlNode> item = ParseCompactMapping(after_dash);
        if (!item.ok()) {
          return item.status();
        }
        seq.sequence.push_back(std::move(*item));
      } else if (rest[0] == '|' || rest[0] == '>') {
        ++idx_;
        absl::StatusOr<YamlNode> item =
            ParseBlockScalar(rest, seq_indent, line_num);
        if (!item.ok()) {
          return item.status();
        }
        seq.sequence.push_back(std::move(*item));
      } else {
        ++idx_;
        absl::StatusOr<YamlNode> item = ParseInlineScalar(rest, line_num);
        if (!item.ok()) {
          return item.status();
        }
        seq.sequence.push_back(std::move(*item));
      }
    }

    return seq;
  }

  // Parse a compact sequence starting at `col` on the current line, followed
  // by any subsequent lines with `-` at `col`.
  absl::StatusOr<YamlNode> ParseCompactNestedSequence(int col) {
    // Temporarily mask the outer '-' with spaces on the current line so
    // ParseBlockSequence sees a normal sequence at `col`.
    std::string saved = lines_[idx_].text;
    for (int i = 0; i < col; ++i) {
      lines_[idx_].text[i] = ' ';
    }
    size_t start_idx = idx_;
    absl::StatusOr<YamlNode> result = ParseBlockSequence(col);
    lines_[start_idx].text = std::move(saved);
    return result;
  }

  // Parse a compact mapping starting at `col` on the current line (e.g.
  // `- name: foo`), followed by subsequent lines indented at `col`.
  absl::StatusOr<YamlNode> ParseCompactMapping(int col) {
    std::string saved = lines_[idx_].text;
    for (int i = 0; i < col; ++i) {
      lines_[idx_].text[i] = ' ';
    }
    size_t start_idx = idx_;
    absl::StatusOr<YamlNode> result = ParseBlockMapping(col);
    lines_[start_idx].text = std::move(saved);
    return result;
  }

  absl::StatusOr<YamlNode> ParseBlockMapping(int map_indent) {
    if (depth_ >= kMaxYamlDepth) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: YAML nesting is too deep",
          idx_ < lines_.size() ? lines_[idx_].number : 1));
    }
    ++depth_;
    DepthGuard depth_guard{&depth_};

    YamlNode map;
    map.type = YamlNode::Type::kMapping;
    map.line = lines_[idx_].number;

    while (true) {
      if (absl::Status st = SkipIgnorable(); !st.ok()) {
        return st;
      }
      if (idx_ >= lines_.size() || IsDocMarker(lines_[idx_].text, "...")) {
        break;
      }
      absl::StatusOr<int> indent = LineIndent(idx_);
      if (!indent.ok()) {
        return indent.status();
      }
      if (*indent < map_indent) {
        break;
      }
      if (*indent > map_indent) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unexpected indentation (expected %d, got %d)",
            lines_[idx_].number, map_indent, *indent));
      }

      const std::string &t = lines_[idx_].text;
      if (IsSequenceItemAt(t, *indent)) {
        break;
      }

      int line_num = lines_[idx_].number;
      absl::string_view rest = absl::string_view(t).substr(*indent);
      size_t colon = FindMappingColon(rest);
      if (colon == std::string::npos) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: expected mapping key ':'", line_num));
      }

      absl::StatusOr<std::string> key =
          ParseKey(rest.substr(0, colon), line_num);
      if (!key.ok()) {
        return key.status();
      }

      size_t val_pos = colon + 1;
      while (val_pos < rest.size() && IsHorizontalSpace(rest[val_pos])) {
        ++val_pos;
      }

      if (val_pos >= rest.size() || rest[val_pos] == '#') {
        // Value is on subsequent lines.
        ++idx_;
        if (absl::Status st = SkipIgnorable(); !st.ok()) {
          return st;
        }
        if (idx_ >= lines_.size() || IsDocMarker(lines_[idx_].text, "...")) {
          YamlNode null_node;
          null_node.line = line_num;
          map.mapping.emplace_back(std::move(*key), std::move(null_node));
          continue;
        }
        absl::StatusOr<int> next_indent = LineIndent(idx_);
        if (!next_indent.ok()) {
          return next_indent.status();
        }
        if (*next_indent > map_indent) {
          absl::StatusOr<YamlNode> val = ParseBlock(*next_indent);
          if (!val.ok()) {
            return val.status();
          }
          map.mapping.emplace_back(std::move(*key), std::move(*val));
        } else if (*next_indent == map_indent &&
                   IsSequenceItemAt(lines_[idx_].text, *next_indent)) {
          // YAML allows a block sequence to be at the same indent as its key.
          absl::StatusOr<YamlNode> val = ParseBlockSequence(*next_indent);
          if (!val.ok()) {
            return val.status();
          }
          map.mapping.emplace_back(std::move(*key), std::move(*val));
        } else {
          YamlNode null_node;
          null_node.line = line_num;
          map.mapping.emplace_back(std::move(*key), std::move(null_node));
        }
        continue;
      }

      absl::string_view val_rest = rest.substr(val_pos);
      if (val_rest[0] == '[' || val_rest[0] == '{') {
        int col = *indent + static_cast<int>(val_pos);
        absl::StatusOr<YamlNode> val = ParseFlowFromCurrentLine(col);
        if (!val.ok()) {
          return val.status();
        }
        map.mapping.emplace_back(std::move(*key), std::move(*val));
      } else if (val_rest[0] == '|' || val_rest[0] == '>') {
        ++idx_;
        absl::StatusOr<YamlNode> val =
            ParseBlockScalar(val_rest, map_indent, line_num);
        if (!val.ok()) {
          return val.status();
        }
        map.mapping.emplace_back(std::move(*key), std::move(*val));
      } else {
        ++idx_;
        absl::StatusOr<YamlNode> val = ParseInlineScalar(val_rest, line_num);
        if (!val.ok()) {
          return val.status();
        }
        map.mapping.emplace_back(std::move(*key), std::move(*val));
      }
    }

    return map;
  }

  absl::StatusOr<std::string> ParseKey(absl::string_view raw, int line_num) {
    std::string trimmed = TrimRight(raw);
    if (trimmed.empty()) {
      return absl::InvalidArgumentError(
          absl::StrFormat("Line %d: empty mapping key", line_num));
    }
    if (trimmed[0] == '"') {
      size_t pos = 0;
      absl::StatusOr<std::string> s =
          ParseDoubleQuoted(trimmed, &pos, line_num);
      if (!s.ok()) {
        return s.status();
      }
      if (pos != trimmed.size()) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unexpected trailing characters in key", line_num));
      }
      return s;
    }
    if (trimmed[0] == '\'') {
      size_t pos = 0;
      absl::StatusOr<std::string> s =
          ParseSingleQuoted(trimmed, &pos, line_num);
      if (!s.ok()) {
        return s.status();
      }
      if (pos != trimmed.size()) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unexpected trailing characters in key", line_num));
      }
      return s;
    }
    return trimmed;
  }

  absl::StatusOr<YamlNode> ParseInlineScalar(absl::string_view s,
                                             int line_num) {
    YamlNode node;
    node.line = line_num;
    if (s.empty()) {
      node.type = YamlNode::Type::kNull;
      return node;
    }
    if (s[0] == '"') {
      size_t pos = 0;
      absl::StatusOr<std::string> val = ParseDoubleQuoted(s, &pos, line_num);
      if (!val.ok()) {
        return val.status();
      }
      while (pos < s.size() && IsHorizontalSpace(s[pos])) {
        ++pos;
      }
      if (pos < s.size() && s[pos] != '#') {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unexpected characters after closing '\"'", line_num));
      }
      node.type = YamlNode::Type::kScalar;
      node.scalar = std::move(*val);
      node.quoted = true;
      return node;
    }
    if (s[0] == '\'') {
      size_t pos = 0;
      absl::StatusOr<std::string> val = ParseSingleQuoted(s, &pos, line_num);
      if (!val.ok()) {
        return val.status();
      }
      while (pos < s.size() && IsHorizontalSpace(s[pos])) {
        ++pos;
      }
      if (pos < s.size() && s[pos] != '#') {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unexpected characters after closing '''", line_num));
      }
      node.type = YamlNode::Type::kScalar;
      node.scalar = std::move(*val);
      node.quoted = true;
      return node;
    }
    std::string plain = StripInlineComment(s);
    if (plain.empty() || IsNullLiteral(plain)) {
      node.type = YamlNode::Type::kNull;
      return node;
    }
    node.type = YamlNode::Type::kScalar;
    node.scalar = std::move(plain);
    node.quoted = false;
    return node;
  }

  absl::StatusOr<YamlNode> ParseBlockScalar(absl::string_view header,
                                            int parent_indent, int line_num) {
    bool folded = (header[0] == '>');
    enum class Chomp { kClip, kStrip, kKeep };
    Chomp chomp = Chomp::kClip;
    int explicit_indent = 0;

    size_t p = 1;
    while (p < header.size() && !IsHorizontalSpace(header[p]) &&
           header[p] != '#') {
      if (header[p] == '-') {
        chomp = Chomp::kStrip;
      } else if (header[p] == '+') {
        chomp = Chomp::kKeep;
      } else if (header[p] >= '1' && header[p] <= '9') {
        explicit_indent = header[p] - '0';
      } else {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: invalid block scalar header '%s'", line_num, header));
      }
      ++p;
    }

    int block_indent =
        explicit_indent > 0 ? (std::max(parent_indent, 0) + explicit_indent) : -1;
    std::vector<std::string> content_lines;

    while (idx_ < lines_.size()) {
      const std::string &t = lines_[idx_].text;
      // Check if line is blank (spaces only).
      size_t first_non_space = 0;
      while (first_non_space < t.size() && t[first_non_space] == ' ') {
        ++first_non_space;
      }
      if (first_non_space == t.size()) {
        content_lines.emplace_back("");
        ++idx_;
        continue;
      }
      int indent = static_cast<int>(first_non_space);
      if (indent <= parent_indent) {
        break;
      }
      if (block_indent == -1) {
        block_indent = indent;
      }
      if (indent < block_indent) {
        break;
      }
      content_lines.push_back(t.substr(block_indent));
      ++idx_;
    }

    // Count trailing empty lines.
    size_t trailing_empty = 0;
    while (!content_lines.empty() && content_lines.back().empty()) {
      content_lines.pop_back();
      ++trailing_empty;
    }

    std::string out;
    if (folded) {
      for (size_t i = 0; i < content_lines.size(); ++i) {
        if (i > 0) {
          if (content_lines[i].empty() || content_lines[i - 1].empty()) {
            out.push_back('\n');
          } else {
            out.push_back(' ');
          }
        }
        out.append(content_lines[i]);
      }
    } else {
      for (size_t i = 0; i < content_lines.size(); ++i) {
        if (i > 0) {
          out.push_back('\n');
        }
        out.append(content_lines[i]);
      }
    }

    if (!content_lines.empty() || chomp == Chomp::kKeep) {
      if (chomp == Chomp::kClip) {
        out.push_back('\n');
      } else if (chomp == Chomp::kKeep) {
        if (!content_lines.empty()) {
          out.push_back('\n');
        }
        out.append(trailing_empty, '\n');
      }
    }

    YamlNode node;
    node.type = YamlNode::Type::kScalar;
    node.scalar = std::move(out);
    node.quoted = true;
    node.line = line_num;
    return node;
  }

  // Flow collection parser (handles multi-line [...] and {...}).
  struct FlowCursor {
    const std::vector<Line> &lines;
    size_t line_idx;
    size_t col;

    bool Eof() const { return line_idx >= lines.size(); }
    int LineNumber() const {
      return Eof() ? (lines.empty() ? 1 : lines.back().number)
                   : lines[line_idx].number;
    }
    char Peek() const { return lines[line_idx].text[col]; }

    void SkipWsAndComments() {
      while (line_idx < lines.size()) {
        const std::string &t = lines[line_idx].text;
        while (col < t.size() && IsHorizontalSpace(t[col])) {
          ++col;
        }
        if (col >= t.size() || t[col] == '#') {
          ++line_idx;
          col = 0;
        } else {
          break;
        }
      }
    }
  };

  absl::StatusOr<YamlNode> ParseFlowFromCurrentLine(int start_col) {
    FlowCursor cur{lines_, idx_, static_cast<size_t>(start_col)};
    absl::StatusOr<YamlNode> node = ParseFlowValue(&cur);
    if (!node.ok()) {
      return node.status();
    }
    // Ensure nothing unexpected remains on the final line of the flow node.
    if (!cur.Eof()) {
      const std::string &t = lines_[cur.line_idx].text;
      while (cur.col < t.size() && IsHorizontalSpace(t[cur.col])) {
        ++cur.col;
      }
      if (cur.col < t.size() && t[cur.col] != '#') {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unexpected trailing characters after flow collection",
            cur.LineNumber()));
      }
      idx_ = cur.line_idx + 1;
    } else {
      idx_ = lines_.size();
    }
    return node;
  }

  absl::StatusOr<YamlNode> ParseFlowValue(FlowCursor *cur) {
    if (depth_ >= kMaxYamlDepth) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: YAML nesting is too deep", cur->LineNumber()));
    }
    ++depth_;
    DepthGuard depth_guard{&depth_};

    cur->SkipWsAndComments();
    if (cur->Eof()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: unexpected end of input in flow collection",
          cur->LineNumber()));
    }
    char c = cur->Peek();
    if (c == '[') {
      return ParseFlowSequence(cur);
    }
    if (c == '{') {
      return ParseFlowMapping(cur);
    }
    return ParseFlowScalar(cur, /*is_key=*/false);
  }

  absl::StatusOr<YamlNode> ParseFlowSequence(FlowCursor *cur) {
    YamlNode seq;
    seq.type = YamlNode::Type::kSequence;
    seq.line = cur->LineNumber();
    ++cur->col; // consume '['

    while (true) {
      cur->SkipWsAndComments();
      if (cur->Eof()) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unterminated '['", seq.line));
      }
      if (cur->Peek() == ']') {
        ++cur->col;
        return seq;
      }
      absl::StatusOr<YamlNode> item = ParseFlowValue(cur);
      if (!item.ok()) {
        return item.status();
      }
      seq.sequence.push_back(std::move(*item));

      cur->SkipWsAndComments();
      if (cur->Eof()) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unterminated '['", seq.line));
      }
      if (cur->Peek() == ',') {
        ++cur->col;
      } else if (cur->Peek() != ']') {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: expected ',' or ']' in flow sequence",
            cur->LineNumber()));
      }
    }
  }

  absl::StatusOr<YamlNode> ParseFlowMapping(FlowCursor *cur) {
    YamlNode map;
    map.type = YamlNode::Type::kMapping;
    map.line = cur->LineNumber();
    ++cur->col; // consume '{'

    while (true) {
      cur->SkipWsAndComments();
      if (cur->Eof()) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unterminated '{'", map.line));
      }
      if (cur->Peek() == '}') {
        ++cur->col;
        return map;
      }
      absl::StatusOr<YamlNode> key_node = ParseFlowScalar(cur, /*is_key=*/true);
      if (!key_node.ok()) {
        return key_node.status();
      }
      cur->SkipWsAndComments();
      if (cur->Eof() || cur->Peek() != ':') {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: expected ':' in flow mapping", cur->LineNumber()));
      }
      ++cur->col; // consume ':'

      absl::StatusOr<YamlNode> val = ParseFlowValue(cur);
      if (!val.ok()) {
        return val.status();
      }
      map.mapping.emplace_back(std::move(key_node->scalar), std::move(*val));

      cur->SkipWsAndComments();
      if (cur->Eof()) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: unterminated '{'", map.line));
      }
      if (cur->Peek() == ',') {
        ++cur->col;
      } else if (cur->Peek() != '}') {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: expected ',' or '}' in flow mapping",
            cur->LineNumber()));
      }
    }
  }

  absl::StatusOr<YamlNode> ParseFlowScalar(FlowCursor *cur, bool is_key) {
    cur->SkipWsAndComments();
    YamlNode node;
    node.line = cur->LineNumber();
    const std::string &t = lines_[cur->line_idx].text;

    if (cur->Peek() == '"') {
      absl::StatusOr<std::string> s =
          ParseDoubleQuoted(t, &cur->col, node.line);
      if (!s.ok()) {
        return s.status();
      }
      node.type = YamlNode::Type::kScalar;
      node.scalar = std::move(*s);
      node.quoted = true;
      return node;
    }
    if (cur->Peek() == '\'') {
      absl::StatusOr<std::string> s =
          ParseSingleQuoted(t, &cur->col, node.line);
      if (!s.ok()) {
        return s.status();
      }
      node.type = YamlNode::Type::kScalar;
      node.scalar = std::move(*s);
      node.quoted = true;
      return node;
    }

    size_t start = cur->col;
    while (cur->col < t.size()) {
      char c = t[cur->col];
      if (c == ',' || c == ']' || c == '}') {
        break;
      }
      if (is_key && c == ':') {
        break;
      }
      if (c == '#' && cur->col > start && IsHorizontalSpace(t[cur->col - 1])) {
        break;
      }
      ++cur->col;
    }
    std::string raw = TrimRight(absl::string_view(t).substr(start, cur->col - start));
    if (raw.empty() || (!is_key && IsNullLiteral(raw))) {
      node.type = YamlNode::Type::kNull;
      return node;
    }
    node.type = YamlNode::Type::kScalar;
    node.scalar = std::move(raw);
    node.quoted = false;
    return node;
  }

  std::vector<Line> lines_;
  size_t idx_ = 0;
  int depth_ = 0;
};

absl::Status ParseBoolScalar(const YamlNode &node, bool *out) {
  if (!node.IsScalar() || node.quoted) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Line %d: expected boolean (true/false)", node.line));
  }
  if (node.scalar == "true" || node.scalar == "True" || node.scalar == "TRUE") {
    *out = true;
    return absl::OkStatus();
  }
  if (node.scalar == "false" || node.scalar == "False" ||
      node.scalar == "FALSE") {
    *out = false;
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError(absl::StrFormat(
      "Line %d: invalid boolean value '%s'", node.line, node.scalar));
}

#if !defined(ADASTRA_USE_PHASER)
absl::Status PopulateMessage(const YamlNode &node,
                             google::protobuf::Message *message);

absl::Status PopulateSingleValue(const YamlNode &value,
                                 const google::protobuf::FieldDescriptor *field,
                                 const google::protobuf::Reflection *reflection,
                                 google::protobuf::Message *message,
                                 bool repeated) {
  using FD = google::protobuf::FieldDescriptor;
  switch (field->cpp_type()) {
  case FD::CPPTYPE_MESSAGE: {
    if (!value.IsMapping() && !value.IsNull()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects a mapping", value.line, field->name()));
    }
    google::protobuf::Message *sub =
        repeated ? reflection->AddMessage(message, field)
                 : reflection->MutableMessage(message, field);
    if (value.IsMapping()) {
      return PopulateMessage(value, sub);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_STRING: {
    if (!value.IsScalar()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects a string scalar", value.line,
          field->name()));
    }
    if (repeated) {
      reflection->AddString(message, field, value.scalar);
    } else {
      reflection->SetString(message, field, value.scalar);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_BOOL: {
    bool b = false;
    if (absl::Status st = ParseBoolScalar(value, &b); !st.ok()) {
      return st;
    }
    if (repeated) {
      reflection->AddBool(message, field, b);
    } else {
      reflection->SetBool(message, field, b);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_INT32: {
    int32_t v = 0;
    if (!value.IsScalar() || !absl::SimpleAtoi(value.scalar, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects an int32, got '%s'", value.line,
          field->name(), value.scalar));
    }
    if (repeated) {
      reflection->AddInt32(message, field, v);
    } else {
      reflection->SetInt32(message, field, v);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_INT64: {
    int64_t v = 0;
    if (!value.IsScalar() || !absl::SimpleAtoi(value.scalar, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects an int64, got '%s'", value.line,
          field->name(), value.scalar));
    }
    if (repeated) {
      reflection->AddInt64(message, field, v);
    } else {
      reflection->SetInt64(message, field, v);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_UINT32: {
    uint32_t v = 0;
    if (!value.IsScalar() || !absl::SimpleAtoi(value.scalar, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects a uint32, got '%s'", value.line,
          field->name(), value.scalar));
    }
    if (repeated) {
      reflection->AddUInt32(message, field, v);
    } else {
      reflection->SetUInt32(message, field, v);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_UINT64: {
    uint64_t v = 0;
    if (!value.IsScalar() || !absl::SimpleAtoi(value.scalar, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects a uint64, got '%s'", value.line,
          field->name(), value.scalar));
    }
    if (repeated) {
      reflection->AddUInt64(message, field, v);
    } else {
      reflection->SetUInt64(message, field, v);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_FLOAT: {
    float v = 0;
    if (!value.IsScalar() || !absl::SimpleAtof(value.scalar, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects a float, got '%s'", value.line,
          field->name(), value.scalar));
    }
    if (repeated) {
      reflection->AddFloat(message, field, v);
    } else {
      reflection->SetFloat(message, field, v);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_DOUBLE: {
    double v = 0;
    if (!value.IsScalar() || !absl::SimpleAtod(value.scalar, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects a double, got '%s'", value.line,
          field->name(), value.scalar));
    }
    if (repeated) {
      reflection->AddDouble(message, field, v);
    } else {
      reflection->SetDouble(message, field, v);
    }
    return absl::OkStatus();
  }
  case FD::CPPTYPE_ENUM: {
    if (!value.IsScalar()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: field '%s' expects an enum scalar", value.line,
          field->name()));
    }
    const google::protobuf::EnumDescriptor *ed = field->enum_type();
    const google::protobuf::EnumValueDescriptor *ev =
        ed->FindValueByName(value.scalar);
    if (ev == nullptr) {
      int32_t num = 0;
      if (absl::SimpleAtoi(value.scalar, &num)) {
        ev = ed->FindValueByNumber(num);
      }
    }
    if (ev == nullptr) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: unknown enum value '%s' for field '%s'", value.line,
          value.scalar, field->name()));
    }
    if (repeated) {
      reflection->AddEnum(message, field, ev);
    } else {
      reflection->SetEnum(message, field, ev);
    }
    return absl::OkStatus();
  }
  }
  return absl::InternalError("Unhandled protobuf field type");
}

absl::Status PopulateMessage(const YamlNode &node,
                             google::protobuf::Message *message) {
  if (node.IsNull()) {
    return absl::OkStatus();
  }
  if (!node.IsMapping()) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Line %d: expected mapping for message %s", node.line,
        message->GetDescriptor()->name()));
  }

  const google::protobuf::Descriptor *desc = message->GetDescriptor();
  const google::protobuf::Reflection *reflection = message->GetReflection();

  for (const auto &[key, val] : node.mapping) {
    const google::protobuf::FieldDescriptor *field = desc->FindFieldByName(key);
    if (field == nullptr) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: unknown field '%s' in message %s", val.line, key,
          desc->name()));
    }

    if (const google::protobuf::OneofDescriptor *oneof =
            field->real_containing_oneof();
        oneof != nullptr) {
      const google::protobuf::FieldDescriptor *existing =
          reflection->GetOneofFieldDescriptor(*message, oneof);
      if (existing != nullptr && existing != field) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: field '%s' conflicts with already-set oneof field '%s'",
            val.line, key, existing->name()));
      }
    }

    if (field->is_repeated()) {
      if (val.IsNull()) {
        continue;
      }
      if (val.IsSequence()) {
        for (const auto &elem : val.sequence) {
          if (absl::Status st = PopulateSingleValue(elem, field, reflection,
                                                    message, /*repeated=*/true);
              !st.ok()) {
            return st;
          }
        }
      } else {
        if (absl::Status st = PopulateSingleValue(val, field, reflection,
                                                  message, /*repeated=*/true);
            !st.ok()) {
          return st;
        }
      }
    } else {
      if (val.IsNull()) {
        continue;
      }
      if (absl::Status st = PopulateSingleValue(val, field, reflection, message,
                                                /*repeated=*/false);
          !st.ok()) {
        return st;
      }
    }
  }
  return absl::OkStatus();
}

#endif // !defined(ADASTRA_USE_PHASER)

absl::Status EncodeYamlMessage(const YamlNode &node,
                               const adastra::schema::MessageSchema &schema,
                               std::string *out);

absl::Status EncodeYamlFieldValue(const YamlNode &value,
                                  const adastra::schema::FieldSchema &field,
                                  std::string *out) {
  if (field.type == adastra::schema::FieldType::kMessage) {
    if (value.IsNull()) {
      adastra::wire::AppendLengthDelimited(field.number, "", out);
      return absl::OkStatus();
    }
    if (!value.IsMapping()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: expected mapping for message field '%s'", value.line,
          field.name));
    }
    std::string sub;
    if (absl::Status s = EncodeYamlMessage(value, *field.message_type, &sub);
        !s.ok()) {
      return s;
    }
    adastra::wire::AppendLengthDelimited(field.number, sub, out);
    return absl::OkStatus();
  }
  if (value.IsNull()) {
    return absl::OkStatus();
  }
  if (!value.IsScalar()) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Line %d: expected scalar for field '%s'", value.line, field.name));
  }
  if (field.type == adastra::schema::FieldType::kBool) {
    bool b = false;
    if (absl::Status s = ParseBoolScalar(value, &b); !s.ok()) {
      return s;
    }
    return adastra::wire::EncodeScalar(field, b ? "true" : "false", false, out);
  }
  return adastra::wire::EncodeScalar(field, value.scalar, value.quoted, out);
}

absl::Status EncodeYamlMessage(const YamlNode &node,
                               const adastra::schema::MessageSchema &schema,
                               std::string *out) {
  if (node.IsNull()) {
    return absl::OkStatus();
  }
  if (!node.IsMapping()) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Line %d: expected YAML mapping for message '%s'", node.line,
        schema.full_name));
  }
  for (const auto &[key, val] : node.mapping) {
    const adastra::schema::FieldSchema *field =
        adastra::wire::FindField(schema, key);
    if (field == nullptr) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Line %d: unknown field '%s' in message '%s'", val.line, key,
          schema.full_name));
    }
    if (field->map_entry) {
      if (val.IsNull()) {
        continue;
      }
      if (!val.IsMapping()) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Line %d: expected mapping for map field '%s'", val.line, key));
      }
      const adastra::schema::FieldSchema *kf =
          adastra::wire::FindField(*field->message_type, "key");
      const adastra::schema::FieldSchema *vf =
          adastra::wire::FindField(*field->message_type, "value");
      for (const auto &[mk, mv] : val.mapping) {
        std::string entry;
        YamlNode knode;
        knode.type = YamlNode::Type::kScalar;
        knode.scalar = mk;
        knode.quoted = true;
        knode.line = mv.line;
        if (absl::Status s = EncodeYamlFieldValue(knode, *kf, &entry);
            !s.ok()) {
          return s;
        }
        if (absl::Status s = EncodeYamlFieldValue(mv, *vf, &entry); !s.ok()) {
          return s;
        }
        adastra::wire::AppendLengthDelimited(field->number, entry, out);
      }
    } else if (field->repeated) {
      if (val.IsNull()) {
        continue;
      }
      if (val.IsSequence()) {
        for (const auto &elem : val.sequence) {
          if (absl::Status s = EncodeYamlFieldValue(elem, *field, out);
              !s.ok()) {
            return s;
          }
        }
      } else {
        if (absl::Status s = EncodeYamlFieldValue(val, *field, out); !s.ok()) {
          return s;
        }
      }
    } else {
      if (absl::Status s = EncodeYamlFieldValue(val, *field, out); !s.ok()) {
        return s;
      }
    }
  }
  return absl::OkStatus();
}

} // namespace

absl::StatusOr<YamlNode> ParseYaml(absl::string_view input) {
  YamlParser parser(input);
  return parser.Parse();
}

absl::StatusOr<std::string>
YamlToWire(const YamlNode &node, const adastra::schema::MessageSchema &schema) {
  std::string bytes;
  if (absl::Status s = EncodeYamlMessage(node, schema, &bytes); !s.ok()) {
    return s;
  }
  return bytes;
}

#if !defined(ADASTRA_USE_PHASER)
absl::Status YamlToProto(const YamlNode &node,
                         google::protobuf::Message *message) {
  return PopulateMessage(node, message);
}

absl::Status ParseYamlToProto(absl::string_view input,
                              google::protobuf::Message *message) {
  absl::StatusOr<YamlNode> node = ParseYaml(input);
  if (!node.ok()) {
    return node.status();
  }
  return YamlToProto(*node, message);
}
#endif

} // namespace adastra::flight
