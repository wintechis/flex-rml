#pragma once

#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

// The attributes of a JSON source that hold a value with a natural datatype (a
// JSON number or a JSON boolean), by the path of the source. An attribute of
// the source that is not in the set holds only JSON strings and null, so a
// reference to it generates simple literals. A source without an entry is not
// read by the JSON reader.
class TypedColumns {
 public:
  static void add(const std::string& source, const std::unordered_set<std::string>& columns) {
    std::lock_guard<std::mutex> lock(mutex());
    auto& entry = sources()[source];
    entry.insert(columns.begin(), columns.end());
  }

  // The set stays valid and unchanged once the source is loaded, which happens
  // before a plan over the source is compiled.
  static const std::unordered_set<std::string>* find(const std::string& source) {
    std::lock_guard<std::mutex> lock(mutex());
    const auto found = sources().find(source);
    return found == sources().end() ? nullptr : &found->second;
  }

 private:
  static std::mutex& mutex() {
    static std::mutex value;
    return value;
  }

  static std::unordered_map<std::string, std::unordered_set<std::string>>& sources() {
    static std::unordered_map<std::string, std::unordered_set<std::string>> value;
    return value;
  }
};
