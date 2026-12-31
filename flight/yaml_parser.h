// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include <google/protobuf/message.h>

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

// Populate a protobuf message from a parsed YamlNode.
absl::Status YamlToProto(const YamlNode &node,
                         google::protobuf::Message *message);

// Parse YAML text directly into a protobuf message.
absl::Status ParseYamlToProto(absl::string_view input,
                              google::protobuf::Message *message);

} // namespace adastra::flight
