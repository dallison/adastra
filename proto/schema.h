// Copyright 2027 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace adastra::schema {

enum class FieldType : uint8_t {
  kDouble = 1,
  kFloat = 2,
  kInt64 = 3,
  kUint64 = 4,
  kInt32 = 5,
  kFixed64 = 6,
  kFixed32 = 7,
  kBool = 8,
  kString = 9,
  kMessage = 11,
  kBytes = 12,
  kUint32 = 13,
  kEnum = 14,
  kSfixed32 = 15,
  kSfixed64 = 16,
  kSint32 = 17,
  kSint64 = 18,
};

struct EnumValueSchema {
  const char *name;
  int32_t number;
};

struct EnumSchema {
  const char *full_name;
  const EnumValueSchema *values;
  size_t value_count;
};

struct MessageSchema;

struct FieldSchema {
  const char *name;
  int32_t number;
  FieldType type;
  bool repeated;
  bool map_entry;
  const MessageSchema *message_type;
  const EnumSchema *enum_type;
};

struct MessageSchema {
  const char *full_name;
  const FieldSchema *fields;
  size_t field_count;
  bool is_map_entry;
};

// Looks up a generated MessageSchema by protobuf full name
// (e.g. "adastra.stagezero.config.Compute").
const MessageSchema *FindMessageSchema(std::string_view full_name);

} // namespace adastra::schema
