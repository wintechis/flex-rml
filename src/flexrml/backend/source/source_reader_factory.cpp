#include "source_reader_factory.h"

#include <filesystem>
#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "csv_source_reader.h"
#include "null_values.h"
#include "json_source_reader.h"
#include "xml_source_reader.h"

namespace {

std::unique_ptr<std::istream> open_csv_stream(
    const std::unordered_map<std::string, std::string>& in_memory_sources,
    const std::string& source_path) {
  if (auto it = in_memory_sources.find(source_path); it != in_memory_sources.end()) {
    return std::make_unique<std::istringstream>(it->second);
  }

  auto file = std::make_unique<std::ifstream>(source_path);
  if (!file->is_open()) {
    throw std::runtime_error("Could not open logical source: " + source_path);
  }
  return file;
}

// Reads a source that declares missing values with rml:null. A field with a
// declared value becomes the empty field, which every executor treats as a
// missing value.
class NullValueReader final : public SourceReader {
 public:
  NullValueReader(std::unique_ptr<SourceReader> reader, const std::vector<std::string>& null_values)
      : reader_(std::move(reader)), null_values_(null_values) {}

  const std::vector<std::string>& header() const override {
    return reader_->header();
  }

  bool next(RowView& row) override {
    if (!reader_->next(row)) {
      return false;
    }
    if (!has_null_value(row.fields)) {
      return true;
    }
    fields_.assign(row.fields.begin(), row.fields.end());
    for (std::string_view& field : fields_) {
      if (is_null_value(field)) {
        field = std::string_view();
      }
    }
    row.fields = fields_;
    return true;
  }

  std::optional<std::size_t> row_count_hint() const override {
    return reader_->row_count_hint();
  }

 private:
  bool is_null_value(std::string_view field) const {
    for (const std::string& null_value : null_values_) {
      if (field == null_value) {
        return true;
      }
    }
    return false;
  }

  bool has_null_value(std::span<const std::string_view> fields) const {
    for (const std::string_view field : fields) {
      if (is_null_value(field)) {
        return true;
      }
    }
    return false;
  }

  std::unique_ptr<SourceReader> reader_;
  const std::vector<std::string>& null_values_;
  std::vector<std::string_view> fields_;
};

std::unique_ptr<SourceReader> create_plain_source_reader(
    const std::unordered_map<std::string, std::string>& in_memory_sources,
    const std::string& source_path);

// A file named `.tsv` is separated by tabs, every other file by commas.
char csv_separator(const std::string& source_path) {
  std::string extension = std::filesystem::path(source_path).extension().string();
  for (char& c : extension) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return extension == ".tsv" ? '\t' : ',';
}

}  // namespace

std::string encode_json_source_config(const std::string& iterator) {
  return std::string(kJsonSourceConfigPrefix) + iterator;
}

std::string encode_json_source_data(const std::string& iterator, const std::string& data) {
  return std::string(kJsonSourceConfigPrefix) + iterator + "\n" + data;
}

std::string encode_xml_source_config(const std::string& iterator) {
  return std::string(kXmlSourceConfigPrefix) + iterator;
}

std::string encode_xml_source_data(const std::string& iterator, const std::string& data) {
  return std::string(kXmlSourceConfigPrefix) + iterator + "\n" + data;
}

std::string encode_csv_source_config(const std::string& data) {
  return std::string(kCsvSourceConfigPrefix) + data;
}

std::tuple<std::string, std::string, bool> split_iterator_and_data(const std::string& value,
                                                                   std::size_t prefix_size) {
  const auto body = value.substr(prefix_size);
  const auto pos = body.find('\n');
  if (pos == std::string::npos) {
    return {body, "", false};
  }
  return {body.substr(0, pos), body.substr(pos + 1), true};
}

std::unique_ptr<SourceReader> create_source_reader(
    const std::unordered_map<std::string, std::string>& in_memory_sources,
    const std::string& source_path) {
  auto reader = create_plain_source_reader(in_memory_sources, source_path);
  const auto null_values = source_null_values.find(source_path);
  if (null_values == source_null_values.end()) {
    return reader;
  }
  return std::make_unique<NullValueReader>(std::move(reader), null_values->second);
}

namespace {

std::unique_ptr<SourceReader> create_plain_source_reader(
    const std::unordered_map<std::string, std::string>& in_memory_sources,
    const std::string& source_path) {
  if (auto it = in_memory_sources.find(source_path); it != in_memory_sources.end()) {
    const std::string& value = it->second;
    if (value.rfind(kCsvSourceConfigPrefix, 0) == 0) {
      return std::make_unique<CsvSourceReader>(
          std::make_unique<std::istringstream>(
              value.substr(std::string_view(kCsvSourceConfigPrefix).size())));
    }
    if (value.rfind(kJsonSourceConfigPrefix, 0) == 0) {
      auto [iterator, data, has_data] = split_iterator_and_data(
          value, std::string_view(kJsonSourceConfigPrefix).size());
      if (!has_data) {
        return std::make_unique<JsonSourceReader>(source_path, iterator);
      }
      return std::make_unique<JsonSourceReader>(
          source_path,
          iterator,
          data);
    }
    if (value.rfind(kXmlSourceConfigPrefix, 0) == 0) {
      auto [iterator, data, has_data] = split_iterator_and_data(
          value, std::string_view(kXmlSourceConfigPrefix).size());
      if (!has_data) {
        return std::make_unique<XmlSourceReader>(source_path, iterator);
      }
      return std::make_unique<XmlSourceReader>(
          source_path,
          iterator,
          data);
    }
  }

  return std::make_unique<CsvSourceReader>(open_csv_stream(in_memory_sources, source_path),
                                           csv_separator(source_path));
}

}  // namespace
