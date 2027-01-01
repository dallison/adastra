// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "proto/message_util.h"
#include "proto/text_format.h"
#if !defined(ADASTRA_USE_PHASER)
#include <google/protobuf/message.h>
#endif

#include <string>
#include <utility>
#include <vector>

namespace adastra::flight {

struct YamlNode {
  enum class Type {
    kNull,
    kScalar,
    kSequence,
    kMapping,
  };

  Type type = Type::kNull;
  std::string scalar;
  bool quoted = false;
  int line = 1;
  std::vector<YamlNode> sequence;
  std::vector<std::pair<std::string, YamlNode>> mapping;

  bool IsNull() const { return type == Type::kNull; }
  bool IsScalar() const { return type == Type::kScalar; }
  bool IsSequence() const { return type == Type::kSequence; }
  bool IsMapping() const { return type == Type::kMapping; }
};

// Parse YAML text into a YamlNode tree.
absl::StatusOr<YamlNode> ParseYaml(absl::string_view input);

// Encode a parsed YamlNode tree into protobuf wire bytes using 'schema'.
absl::StatusOr<std::string>
YamlToWire(const YamlNode &node, const adastra::schema::MessageSchema &schema);

#if !defined(ADASTRA_USE_PHASER)
// Populate a protobuf message from a parsed YamlNode.
absl::Status YamlToProto(const YamlNode &node,
                         google::protobuf::Message *message);

// Parse YAML text directly into a protobuf message.
absl::Status ParseYamlToProto(absl::string_view input,
                              google::protobuf::Message *message);
#else
template <typename Message>
absl::Status YamlToProto(const YamlNode &node, Message *message) {
  const adastra::schema::MessageSchema *s =
      adastra::schema::FindMessageSchema(Message::FullName());
  if (s == nullptr) {
    return absl::NotFoundError("No schema registered for " +
                               std::string(Message::FullName()));
  }
  absl::StatusOr<std::string> bytes = YamlToWire(node, *s);
  if (!bytes.ok()) {
    return bytes.status();
  }
  message->Clear();
  if (!message->ParseFromArray(bytes->data(), bytes->size())) {
    return absl::InvalidArgumentError("Failed to parse YAML wire bytes for " +
                                      std::string(Message::FullName()));
  }
  return absl::OkStatus();
}

template <typename Message>
absl::Status ParseYamlToProto(absl::string_view input, Message *message) {
  absl::StatusOr<YamlNode> root = ParseYaml(input);
  if (!root.ok()) {
    return root.status();
  }
  return YamlToProto(*root, message);
}
#endif

} // namespace adastra::flight
