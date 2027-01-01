// Copyright 2027 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "proto/schema.h"

#include <cstdint>
#include <string>

#if !defined(ADASTRA_USE_PHASER)
#include <google/protobuf/text_format.h>
#endif

namespace adastra {

// Low-level protobuf wire encoding helpers used by both the text-format and
// YAML schema-driven parsers.
namespace wire {

void AppendVarint(uint64_t value, std::string *out);
void AppendTag(int32_t field_number, uint32_t wire_type, std::string *out);
void AppendFixed32(uint32_t value, std::string *out);
void AppendFixed64(uint64_t value, std::string *out);
void AppendLengthDelimited(int32_t field_number, absl::string_view bytes,
                           std::string *out);
uint64_t ZigZag64(int64_t v);
uint32_t ZigZag32(int32_t v);

// Encodes a single scalar/enum value for 'field' into 'out'.
absl::Status EncodeScalar(const schema::FieldSchema &field,
                          absl::string_view text, bool is_quoted_string,
                          std::string *out);

const schema::FieldSchema *FindField(const schema::MessageSchema &schema,
                                     absl::string_view name);

} // namespace wire

// Parses protobuf text format into protobuf wire bytes using 'schema'.
absl::StatusOr<std::string>
TextFormatToWire(absl::string_view input, const schema::MessageSchema &schema);

// Parses protobuf text format into 'message'.  Uses google::protobuf::TextFormat
// in Google protobuf mode, and the schema-driven parser in Phaser mode.
template <typename Message>
absl::Status ParseTextFormat(absl::string_view input, Message *message) {
#if defined(ADASTRA_USE_PHASER)
  const schema::MessageSchema *s =
      schema::FindMessageSchema(Message::FullName());
  if (s == nullptr) {
    return absl::NotFoundError("No schema registered for " +
                               std::string(Message::FullName()));
  }
  absl::StatusOr<std::string> bytes = TextFormatToWire(input, *s);
  if (!bytes.ok()) {
    return bytes.status();
  }
  message->Clear();
  if (!message->ParseFromArray(bytes->data(), bytes->size())) {
    return absl::InvalidArgumentError("Failed to parse wire bytes for " +
                                      std::string(Message::FullName()));
  }
  return absl::OkStatus();
#else
  if (!google::protobuf::TextFormat::ParseFromString(std::string(input),
                                                     message)) {
    return absl::InvalidArgumentError("Failed to parse text format protobuf");
  }
  return absl::OkStatus();
#endif
}

} // namespace adastra
