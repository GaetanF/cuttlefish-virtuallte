/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tl/expected.hpp"

// A strict JSON reader (RFC 8259) for the dispatchers' three inputs: the
// farm's farm.json, the compatibility manifest and the Cuttlefish instance
// configuration. The dispatchers link only the C++ standard library
// statically and glibc dynamically, so they cannot use jsoncpp (a shared
// library built against the shared libstdc++).
//
// Stricter than JSON requires on one point: an object with a duplicate key is
// refused.
namespace cuttlefish::dispatch::json {

class Value {
 public:
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::kNull; }
  bool is_bool() const { return type_ == Type::kBool; }
  bool is_number() const { return type_ == Type::kNumber; }
  bool is_string() const { return type_ == Type::kString; }
  bool is_array() const { return type_ == Type::kArray; }
  bool is_object() const { return type_ == Type::kObject; }
  // A number written without fraction or exponent that fits in int64_t.
  bool is_integer() const { return type_ == Type::kNumber && integer_; }

  bool as_bool() const { return bool_; }
  int64_t as_integer() const { return int_; }
  const std::string& as_string() const { return string_; }
  const std::vector<Value>& items() const { return items_; }
  const std::vector<std::pair<std::string, Value>>& members() const {
    return members_;
  }

  // The member named `key` of an object, or nullptr.
  const Value* Find(std::string_view key) const;

  static std::string TypeName(Type type);

 private:
  friend class Parser;
  Type type_ = Type::kNull;
  bool bool_ = false;
  bool integer_ = false;
  int64_t int_ = 0;
  std::string string_;
  std::vector<Value> items_;
  std::vector<std::pair<std::string, Value>> members_;
};

// Parses a whole document. The error gives the line and column.
tl::expected<Value, std::string> Parse(std::string_view text);

}  // namespace cuttlefish::dispatch::json
