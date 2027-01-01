// Copyright 2027 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#pragma once

// Helpers for code that is built with either Google's protobuf or Phaser,
// as chosen by the //:protobuf_library build flag.
//
// Phaser's generated API is close to protobuf's, but these differences matter:
//  - Copying or assigning a message copies a handle to it, not its contents.
//    A handle for a nested message refers to the message that contains it and
//    must not outlive it.  Use CloneMessage or CopyMessage.
//  - ByteSizeLong is the size of Phaser's own format.  Use SerializedSize.
//  - String fields are returned as std::string_view.
//  - add_foo() returns a handle rather than a pointer.  Use MessagePtr.
//  - There is no kFoo enumerator for the cases of a oneof.  kFooFieldNumber has
//    the same value and is in both.
//  - Any holds only the serialized message.  Use PackAny, IsAny and UnpackAny.

#include <cstddef>
#include <string>
#include <string_view>

#if defined(ADASTRA_USE_PHASER)
#include "phaser/runtime/runtime.h"
#include <vector>
#else
#include <google/protobuf/message_lite.h>
#include <google/protobuf/repeated_ptr_field.h>
#endif

namespace adastra {

// The number of bytes in the protobuf wire format of a message.
template <typename M> size_t SerializedSize(const M &message) {
#if defined(ADASTRA_USE_PHASER)
  return message.SerializedSize();
#else
  return message.ByteSizeLong();
#endif
}

// Replaces the contents of 'dest' with a copy of 'src'.
template <typename M> void CopyMessage(const M &src, M *dest) {
#if defined(ADASTRA_USE_PHASER)
  // Phaser's CopyFrom merges.
  if (&src == dest) {
    return;
  }
  dest->Clear();
#endif
  dest->CopyFrom(src);
}

// Returns a copy that shares nothing with 'src'.
template <typename M> M CloneMessage(const M &src) {
  M copy;
  CopyMessage(src, &copy);
  return copy;
}

// Returns a pointer to the message returned by add_foo().  For a temporary the
// pointer is valid until the end of the full expression.
template <typename M> M *MessagePtr(M *message) { return message; }
#if defined(ADASTRA_USE_PHASER)
template <typename M> M *MessagePtr(M &&message) { return &message; }
#endif

// The type for passing a repeated message field as an argument.
#if defined(ADASTRA_USE_PHASER)
// Each of Phaser's repeated fields has its own type, so this holds handles to
// the elements of one.  It must not outlive the message.
template <typename M> class RepeatedMessages {
public:
  template <typename Field> RepeatedMessages(const Field &field) {
    messages_.reserve(field.size());
    for (const auto &message : field) {
      messages_.push_back(message);
    }
  }
  auto begin() const { return messages_.begin(); }
  auto end() const { return messages_.end(); }
  size_t size() const { return messages_.size(); }
  bool empty() const { return messages_.empty(); }

private:
  std::vector<M> messages_;
};
#else
template <typename M>
using RepeatedMessages = google::protobuf::RepeatedPtrField<M>;
#endif

// Stores a message in an Any.
template <typename M, typename AnyType>
bool PackAny(const M &message, AnyType *any) {
#if defined(ADASTRA_USE_PHASER)
  std::string value;
  if (!message.SerializeToString(&value)) {
    return false;
  }
  any->set_type_url("type.googleapis.com/" + std::string(M::FullName()));
  any->set_value(value);
  return true;
#else
  return any->PackFrom(message);
#endif
}

// Whether an Any holds a message of type M.
template <typename M, typename AnyType> bool IsAny(const AnyType &any) {
#if defined(ADASTRA_USE_PHASER)
  const std::string_view url = any.type_url();
  const size_t slash = url.rfind('/');
  return slash != std::string_view::npos &&
         url.substr(slash + 1) == M::FullName();
#else
  return any.template Is<M>();
#endif
}

// Gets the message from an Any.  Returns false if it is not of type M.
template <typename M, typename AnyType>
bool UnpackAny(const AnyType &any, M *message) {
#if defined(ADASTRA_USE_PHASER)
  if (!IsAny<M>(any)) {
    return false;
  }
  const std::string_view value = any.value();
  message->Clear();
  return message->ParseFromArray(value.data(), value.size());
#else
  return any.UnpackTo(message);
#endif
}

} // namespace adastra
