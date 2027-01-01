// Copyright 2027 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#include "proto/text_format.h"

#include "absl/strings/numbers.h"
#include "absl/strings/str_format.h"

#include <cctype>
#include <cstring>

namespace adastra {

namespace wire {

void AppendVarint(uint64_t value, std::string *out) {
  while (value >= 0x80) {
    out->push_back(static_cast<char>((value & 0x7f) | 0x80));
    value >>= 7;
  }
  out->push_back(static_cast<char>(value));
}

void AppendTag(int32_t field_number, uint32_t wire_type, std::string *out) {
  AppendVarint((static_cast<uint64_t>(field_number) << 3) | wire_type, out);
}

void AppendFixed32(uint32_t value, std::string *out) {
  for (int i = 0; i < 4; ++i) {
    out->push_back(static_cast<char>((value >> (i * 8)) & 0xff));
  }
}

void AppendFixed64(uint64_t value, std::string *out) {
  for (int i = 0; i < 8; ++i) {
    out->push_back(static_cast<char>((value >> (i * 8)) & 0xff));
  }
}

void AppendLengthDelimited(int32_t field_number, absl::string_view bytes,
                           std::string *out) {
  AppendTag(field_number, 2, out);
  AppendVarint(bytes.size(), out);
  out->append(bytes.data(), bytes.size());
}

uint64_t ZigZag64(int64_t v) {
  return (static_cast<uint64_t>(v) << 1) ^
         static_cast<uint64_t>(v >> 63);
}

uint32_t ZigZag32(int32_t v) {
  return (static_cast<uint32_t>(v) << 1) ^
         static_cast<uint32_t>(v >> 31);
}

const schema::FieldSchema *FindField(const schema::MessageSchema &schema,
                                     absl::string_view name) {
  for (size_t i = 0; i < schema.field_count; ++i) {
    if (name == schema.fields[i].name) {
      return &schema.fields[i];
    }
  }
  return nullptr;
}

absl::Status EncodeScalar(const schema::FieldSchema &field,
                          absl::string_view text, bool is_quoted_string,
                          std::string *out) {
  using FT = schema::FieldType;
  switch (field.type) {
  case FT::kString:
  case FT::kBytes:
    AppendLengthDelimited(field.number, text, out);
    return absl::OkStatus();
  case FT::kBool: {
    bool v = false;
    if (text == "true" || text == "True" || text == "TRUE" || text == "1" ||
        text == "t") {
      v = true;
    } else if (text == "false" || text == "False" || text == "FALSE" ||
               text == "0" || text == "f") {
      v = false;
    } else {
      return absl::InvalidArgumentError(
          absl::StrFormat("Invalid bool value '%s' for field '%s'", text,
                          field.name));
    }
    AppendTag(field.number, 0, out);
    AppendVarint(v ? 1 : 0, out);
    return absl::OkStatus();
  }
  case FT::kInt32: {
    int32_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid int32 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 0, out);
    AppendVarint(static_cast<uint64_t>(static_cast<int64_t>(v)), out);
    return absl::OkStatus();
  }
  case FT::kInt64: {
    int64_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid int64 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 0, out);
    AppendVarint(static_cast<uint64_t>(v), out);
    return absl::OkStatus();
  }
  case FT::kUint32: {
    uint32_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid uint32 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 0, out);
    AppendVarint(v, out);
    return absl::OkStatus();
  }
  case FT::kUint64: {
    uint64_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid uint64 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 0, out);
    AppendVarint(v, out);
    return absl::OkStatus();
  }
  case FT::kSint32: {
    int32_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid sint32 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 0, out);
    AppendVarint(ZigZag32(v), out);
    return absl::OkStatus();
  }
  case FT::kSint64: {
    int64_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid sint64 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 0, out);
    AppendVarint(ZigZag64(v), out);
    return absl::OkStatus();
  }
  case FT::kFixed32: {
    uint32_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid fixed32 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 5, out);
    AppendFixed32(v, out);
    return absl::OkStatus();
  }
  case FT::kSfixed32: {
    int32_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid sfixed32 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 5, out);
    AppendFixed32(static_cast<uint32_t>(v), out);
    return absl::OkStatus();
  }
  case FT::kFixed64: {
    uint64_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid fixed64 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 1, out);
    AppendFixed64(v, out);
    return absl::OkStatus();
  }
  case FT::kSfixed64: {
    int64_t v = 0;
    if (!absl::SimpleAtoi(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid sfixed64 '%s' for field '%s'", text, field.name));
    }
    AppendTag(field.number, 1, out);
    AppendFixed64(static_cast<uint64_t>(v), out);
    return absl::OkStatus();
  }
  case FT::kFloat: {
    float v = 0;
    if (!absl::SimpleAtof(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid float '%s' for field '%s'", text, field.name));
    }
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    AppendTag(field.number, 5, out);
    AppendFixed32(bits, out);
    return absl::OkStatus();
  }
  case FT::kDouble: {
    double v = 0;
    if (!absl::SimpleAtod(text, &v)) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Invalid double '%s' for field '%s'", text, field.name));
    }
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    AppendTag(field.number, 1, out);
    AppendFixed64(bits, out);
    return absl::OkStatus();
  }
  case FT::kEnum: {
    int32_t v = 0;
    if (field.enum_type != nullptr) {
      for (size_t i = 0; i < field.enum_type->value_count; ++i) {
        if (text == field.enum_type->values[i].name) {
          v = field.enum_type->values[i].number;
          AppendTag(field.number, 0, out);
          AppendVarint(static_cast<uint64_t>(static_cast<int64_t>(v)), out);
          return absl::OkStatus();
        }
      }
    }
    if (!is_quoted_string && absl::SimpleAtoi(text, &v)) {
      AppendTag(field.number, 0, out);
      AppendVarint(static_cast<uint64_t>(static_cast<int64_t>(v)), out);
      return absl::OkStatus();
    }
    return absl::InvalidArgumentError(absl::StrFormat(
        "Unknown enum value '%s' for field '%s'", text, field.name));
  }
  case FT::kMessage:
    return absl::InvalidArgumentError(
        absl::StrFormat("Expected message for field '%s'", field.name));
  }
  return absl::InternalError("Unhandled field type");
}

} // namespace wire

namespace {

class TextParser {
public:
  explicit TextParser(absl::string_view input) : input_(input) {}

  absl::Status ParseMessage(const schema::MessageSchema &schema,
                            char close_char, std::string *out, int depth = 0) {
    if (depth > 100) {
      return absl::InvalidArgumentError(
          "Message nesting exceeds maximum depth of 100");
    }
    while (true) {
      SkipSpaceAndComments();
      if (pos_ >= input_.size()) {
        if (close_char != '\0') {
          return absl::InvalidArgumentError(
              absl::StrFormat("Unexpected EOF, expected '%c'", close_char));
        }
        return absl::OkStatus();
      }
      if (close_char != '\0' && input_[pos_] == close_char) {
        ++pos_;
        return absl::OkStatus();
      }
      absl::StatusOr<std::string> name = ParseIdent();
      if (!name.ok()) {
        return name.status();
      }
      const schema::FieldSchema *field = wire::FindField(schema, *name);
      if (field == nullptr) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Unknown field '%s' in message '%s'", *name, schema.full_name));
      }
      SkipSpaceAndComments();
      if (pos_ < input_.size() && input_[pos_] == ':') {
        ++pos_;
        SkipSpaceAndComments();
      }
      if (pos_ < input_.size() && input_[pos_] == '[') {
        if (!field->repeated) {
          return absl::InvalidArgumentError(absl::StrFormat(
              "List value for non-repeated field '%s'", field->name));
        }
        ++pos_;
        SkipSpaceAndComments();
        if (pos_ < input_.size() && input_[pos_] == ']') {
          ++pos_;
        } else {
          while (true) {
            if (absl::Status s = ParseFieldValue(*field, out, depth); !s.ok()) {
              return s;
            }
            SkipSpaceAndComments();
            if (pos_ < input_.size() && input_[pos_] == ',') {
              ++pos_;
              SkipSpaceAndComments();
              continue;
            }
            if (pos_ < input_.size() && input_[pos_] == ']') {
              ++pos_;
              break;
            }
            return absl::InvalidArgumentError("Expected ',' or ']' in list");
          }
        }
      } else {
        if (absl::Status s = ParseFieldValue(*field, out, depth); !s.ok()) {
          return s;
        }
      }
      SkipSpaceAndComments();
      if (pos_ < input_.size() &&
          (input_[pos_] == ',' || input_[pos_] == ';')) {
        ++pos_;
      }
    }
  }

private:
  void SkipSpaceAndComments() {
    while (pos_ < input_.size()) {
      char c = input_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos_;
      } else if (c == '#') {
        while (pos_ < input_.size() && input_[pos_] != '\n') {
          ++pos_;
        }
      } else {
        break;
      }
    }
  }

  absl::StatusOr<std::string> ParseIdent() {
    SkipSpaceAndComments();
    size_t start = pos_;
    while (pos_ < input_.size() &&
           (std::isalnum(static_cast<unsigned char>(input_[pos_])) ||
            input_[pos_] == '_')) {
      ++pos_;
    }
    if (pos_ == start) {
      return absl::InvalidArgumentError(
          absl::StrFormat("Expected identifier at offset %zu", pos_));
    }
    return std::string(input_.substr(start, pos_ - start));
  }

  absl::StatusOr<std::string> ParseString() {
    std::string result;
    while (true) {
      SkipSpaceAndComments();
      if (pos_ >= input_.size() ||
          (input_[pos_] != '"' && input_[pos_] != '\'')) {
        break;
      }
      char quote = input_[pos_++];
      while (pos_ < input_.size() && input_[pos_] != quote) {
        char c = input_[pos_++];
        if (c == '\\') {
          if (pos_ >= input_.size()) {
            return absl::InvalidArgumentError("Unterminated escape in string");
          }
          char e = input_[pos_++];
          switch (e) {
          case 'n': result.push_back('\n'); break;
          case 'r': result.push_back('\r'); break;
          case 't': result.push_back('\t'); break;
          case '\\': result.push_back('\\'); break;
          case '"': result.push_back('"'); break;
          case '\'': result.push_back('\''); break;
          case 'a': result.push_back('\a'); break;
          case 'b': result.push_back('\b'); break;
          case 'f': result.push_back('\f'); break;
          case 'v': result.push_back('\v'); break;
          case 'x': {
            if (pos_ + 2 > input_.size()) {
              return absl::InvalidArgumentError("Short hex escape");
            }
            unsigned int val = 0;
            for (int k = 0; k < 2; ++k) {
              char h = input_[pos_++];
              val <<= 4;
              if (h >= '0' && h <= '9') val |= (h - '0');
              else if (h >= 'a' && h <= 'f') val |= (h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') val |= (h - 'A' + 10);
              else return absl::InvalidArgumentError("Invalid hex escape");
            }
            result.push_back(static_cast<char>(val));
            break;
          }
          default:
            if (e >= '0' && e <= '7') {
              unsigned int val = e - '0';
              for (int k = 0; k < 2 && pos_ < input_.size() &&
                              input_[pos_] >= '0' && input_[pos_] <= '7';
                   ++k) {
                val = (val << 3) | (input_[pos_++] - '0');
              }
              result.push_back(static_cast<char>(val));
            } else {
              result.push_back(e);
            }
            break;
          }
        } else {
          result.push_back(c);
        }
      }
      if (pos_ >= input_.size() || input_[pos_] != quote) {
        return absl::InvalidArgumentError("Unterminated string literal");
      }
      ++pos_;
    }
    return result;
  }

  absl::StatusOr<std::string> ParseToken() {
    SkipSpaceAndComments();
    size_t start = pos_;
    while (pos_ < input_.size()) {
      char c = input_[pos_];
      if (std::isspace(static_cast<unsigned char>(c)) || c == ',' ||
          c == ';' || c == '}' || c == '>' || c == ']' || c == '#') {
        break;
      }
      ++pos_;
    }
    if (pos_ == start) {
      return absl::InvalidArgumentError(
          absl::StrFormat("Expected value at offset %zu", pos_));
    }
    return std::string(input_.substr(start, pos_ - start));
  }

  absl::Status ParseFieldValue(const schema::FieldSchema &field,
                               std::string *out, int depth) {
    SkipSpaceAndComments();
    if (field.type == schema::FieldType::kMessage) {
      if (pos_ >= input_.size() ||
          (input_[pos_] != '{' && input_[pos_] != '<')) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "Expected '{' for message field '%s'", field.name));
      }
      char close_char = (input_[pos_] == '{') ? '}' : '>';
      ++pos_;
      std::string sub;
      if (absl::Status s =
              ParseMessage(*field.message_type, close_char, &sub, depth + 1);
          !s.ok()) {
        return s;
      }
      wire::AppendLengthDelimited(field.number, sub, out);
      return absl::OkStatus();
    }
    if (pos_ < input_.size() &&
        (input_[pos_] == '"' || input_[pos_] == '\'')) {
      absl::StatusOr<std::string> str = ParseString();
      if (!str.ok()) {
        return str.status();
      }
      return wire::EncodeScalar(field, *str, /*is_quoted_string=*/true, out);
    }
    absl::StatusOr<std::string> tok = ParseToken();
    if (!tok.ok()) {
      return tok.status();
    }
    return wire::EncodeScalar(field, *tok, /*is_quoted_string=*/false, out);
  }

  absl::string_view input_;
  size_t pos_ = 0;
};

} // namespace

absl::StatusOr<std::string>
TextFormatToWire(absl::string_view input, const schema::MessageSchema &schema) {
  TextParser parser(input);
  std::string bytes;
  if (absl::Status s = parser.ParseMessage(schema, '\0', &bytes); !s.ok()) {
    return s;
  }
  return bytes;
}

} // namespace adastra
