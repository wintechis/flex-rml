#include "complex_executor.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "csv_row.h"
#include "definitions.h"
#include "join_program.h"
#include "source_reader_factory.h"
#include "term_cache.h"
#include "term_program.h"
#include "utils.h"
#include "xxhash.h"

namespace fs = std::filesystem;

constexpr std::size_t kOutputBufferReserve = 64 * 1024;
static const std::string kConstantTermMapType = "constant";

static void create_parent_directories_if_needed(const fs::path& path) {
  const auto parent = path.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent);
  }
}

static void initialize_row_map(std::unordered_map<std::string, std::string>& row,
                               const std::vector<std::string>& joined_headers) {
  row.clear();
  row.reserve(joined_headers.size());
  for (const auto& name : joined_headers) {
    row.try_emplace(name);
  }
}

static void update_row_map(std::unordered_map<std::string, std::string>& row,
                           const std::vector<std::string>& joined_headers,
                           const std::vector<std::string_view>& joined_row) {
  for (std::size_t i = 0; i < joined_row.size(); ++i) {
    auto it = row.find(joined_headers[i]);
    if (it != row.end()) {
      it->second = joined_row[i];
    }
  }
}

static bool render_runtime_term(const CompiledRuntimeTerm& term,
                                int line_count,
                                const std::string& input_file_name,
                                const std::vector<std::string_view>& joined_row,
                                const std::string& base_uri,
                                std::unordered_map<std::string, std::string>& row,
                                std::string& out,
                                std::string& scratch,
                                std::string& function_value) {
  const std::vector<std::string>& content = term.content;
  switch (term.render_op) {
    case CompiledRuntimeTerm::RenderOp::Null:
      return false;
    case CompiledRuntimeTerm::RenderOp::Function:
      function_value = handle_function_call(content[0], line_count, input_file_name, row);
      if (function_value == "NULL") {
        return false;
      }
      create_operator_into(function_value, kConstantTermMapType, content[2],
                           content.size() > 3 ? content[3] : "",
                           content.size() > 4 ? content[4] : "",
                           base_uri, row, out, scratch);
      return true;
    case CompiledRuntimeTerm::RenderOp::Preformatted:
      out = content[0];
      return true;
    case CompiledRuntimeTerm::RenderOp::Compiled:
      render_compiled_term(term.compiled, joined_row, base_uri, out, scratch);
      return true;
    case CompiledRuntimeTerm::RenderOp::Fallback:
      create_operator_into(content[0], content[1], content[2],
                           content.size() > 3 ? content[3] : "",
                           content.size() > 4 ? content[4] : "",
                           base_uri, row, out, scratch);
      return true;
  }
  return false;
}

static void reset_complex_term_cache(CompiledComplexRenderPlan& plan) {
  reset_term_cache(plan.term_cache_entries);
}

static bool render_cached_runtime_term(const CompiledRuntimeTerm& term,
                                       int line_count,
                                       const std::string& input_file_name,
                                       const std::vector<std::string_view>& joined_row,
                                       const std::string& base_uri,
                                       std::unordered_map<std::string, std::string>& row,
                                       int cache_id,
                                       std::vector<TermCacheEntry>& cache_entries,
                                       std::string& out,
                                       std::string& scratch,
                                       std::string& function_value) {
  if (cache_id < 0) {
    return render_runtime_term(term, line_count, input_file_name, joined_row, base_uri, row, out, scratch, function_value);
  }

  TermCacheEntry& entry = cache_entries[static_cast<std::size_t>(cache_id)];
  if (!entry.computed) {
    entry.value.clear();
    if (!render_runtime_term(term, line_count, input_file_name, joined_row, base_uri, row, entry.value, entry.scratch, function_value)) {
      return false;
    }
    entry.computed = true;
  }
  out = entry.value;
  return true;
}

static uint64_t combined_hash_views(const std::vector<std::string_view>& fields) {
  uint64_t hash = 0;
  for (const auto& field : fields) {
    uint64_t field_hash = XXH3_64bits(field.data(), field.size());
    hash ^= field_hash + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
  }
  return hash;
}

// Build header mapping and return header vector and index map.
std::pair<std::vector<std::string>, std::unordered_map<std::string, int>> build_header(const std::vector<std::string>& original,
                                                                                      const std::string& prefix) {
  std::vector<std::string> headers;
  std::unordered_map<std::string, int> header_idx;

  for (int i = 0; i < original.size(); ++i) {
    std::string full = prefix + "_" + original[i];
    headers.push_back(full);
    header_idx[full] = i;
  }

  return {headers, header_idx};
}

// Get projected column indices from a header mapping
std::vector<int> get_projected_indices(const std::vector<std::string>& proj_attrs, const std::string& prefix, const std::unordered_map<std::string, int>& header_idx) {
  std::vector<int> indices;

  for (const auto& attr : proj_attrs) {
    std::string full = prefix + "_" + attr;
    auto it = header_idx.find(full);  // Efficient lookup

    if (it == header_idx.end()) {
      throw std::runtime_error("Attribute not found: '" + full + "'");
    }

    indices.push_back(it->second);
  }

  return indices;
}

struct JoinBinding {
  int index = -1;
  std::string constant;
};

struct JoinKey128 {
  XXH64_hash_t low = 0;
  XXH64_hash_t high = 0;

  bool operator==(const JoinKey128& other) const {
    return low == other.low && high == other.high;
  }
};

struct JoinKey128Hasher {
  auto operator()(const JoinKey128& key) const noexcept -> std::uint64_t {
    return key.low ^ (key.high + 0x9e3779b97f4a7c15ULL + (key.low << 6) + (key.low >> 2));
  }
};

struct JoinRowBucket {
  std::size_t first = 0;
  std::vector<std::size_t> overflow;
  bool has_first = false;

  void push_back(std::size_t row_index) {
    if (!has_first) {
      first = row_index;
      has_first = true;
      return;
    }
    overflow.push_back(row_index);
  }

  struct Iterator {
    const JoinRowBucket* bucket = nullptr;
    std::size_t position = 0;

    std::size_t operator*() const {
      return position == 0 ? bucket->first : bucket->overflow[position - 1];
    }

    Iterator& operator++() {
      ++position;
      return *this;
    }

    bool operator!=(const Iterator& other) const {
      return bucket != other.bucket || position != other.position;
    }
  };

  Iterator begin() const {
    return {this, 0};
  }

  Iterator end() const {
    return {this, has_first ? overflow.size() + 1 : 0};
  }
};

using JoinHashTable = ankerl::unordered_dense::map<JoinKey128,
                                                   JoinRowBucket,
                                                   JoinKey128Hasher>;
using RowHashSet = ankerl::unordered_dense::set<uint64_t>;

struct JoinRowStore {
  std::vector<std::string> values;
  std::size_t column_count = 0;

  std::size_t append_row(const std::vector<std::string_view>& row) {
    const std::size_t row_index = column_count == 0 ? 0 : values.size() / column_count;
    for (std::string_view value : row) {
      values.emplace_back(value);
    }
    return row_index;
  }
};

struct BuiltJoinHashTable {
  JoinHashTable hash_table;
  JoinRowStore rows;
};

static std::optional<std::uintmax_t> file_size_hint(const std::string& path) {
  std::error_code error;
  if (!fs::is_regular_file(path, error) || error) {
    return std::nullopt;
  }
  const auto size = fs::file_size(path, error);
  if (error) {
    return std::nullopt;
  }
  return size;
}

static bool should_build_right_side(const SourceReader& left_reader,
                                    const SourceReader& right_reader,
                                    const std::string& left_path,
                                    const std::string& right_path,
                                    std::size_t left_projected_columns,
                                    std::size_t right_projected_columns) {
  constexpr long double kBuildSideSwitchMargin = 0.90L;
  const auto projected_width = [](std::size_t columns) -> long double {
    return static_cast<long double>(std::max<std::size_t>(columns, 1));
  };
  const auto should_switch = [kBuildSideSwitchMargin](long double left_cost, long double right_cost) {
    return right_cost < left_cost * kBuildSideSwitchMargin;
  };

  const auto left_count_hint = left_reader.row_count_hint();
  const auto right_count_hint = right_reader.row_count_hint();
  if (left_count_hint && right_count_hint) {
    const long double left_cost = static_cast<long double>(*left_count_hint) * projected_width(left_projected_columns);
    const long double right_cost = static_cast<long double>(*right_count_hint) * projected_width(right_projected_columns);
    return should_switch(left_cost, right_cost);
  }

  const auto left_size_hint = file_size_hint(left_path);
  const auto right_size_hint = file_size_hint(right_path);
  if (left_size_hint && right_size_hint) {
    const long double left_cost = static_cast<long double>(*left_size_hint) * projected_width(left_projected_columns);
    const long double right_cost = static_cast<long double>(*right_size_hint) * projected_width(right_projected_columns);
    return should_switch(left_cost, right_cost);
  }

  return false;
}

static std::optional<std::size_t> estimate_build_rows(const SourceReader& reader,
                                                      const std::string& path) {
  if (const auto row_count = reader.row_count_hint()) {
    return row_count;
  }

  constexpr std::uintmax_t kEstimatedCsvRowBytes = 192;
  const auto size_hint = file_size_hint(path);
  if (!size_hint) {
    return std::nullopt;
  }

  return static_cast<std::size_t>(std::max<std::uintmax_t>(1, *size_hint / kEstimatedCsvRowBytes));
}

static std::size_t estimated_cell_count(std::size_t rows, std::size_t columns) {
  if (rows == 0 || columns == 0) {
    return 0;
  }
  const std::size_t max_size = std::numeric_limits<std::size_t>::max();
  if (rows > max_size / columns) {
    return max_size;
  }
  return rows * columns;
}

JoinKey128 build_join_key(const std::vector<std::string>& row,
                          const std::vector<JoinBinding>& join_bindings) {
  JoinKey128 key;
  for (const auto& binding : join_bindings) {
    const std::string& value = binding.index >= 0 ? row[binding.index] : binding.constant;
    key.low = XXH64(value.data(), value.size(), key.low ^ value.size());
    key.high = XXH64(value.data(), value.size(), key.high ^ 0x9e3779b97f4a7c15ULL ^ value.size());
  }
  return key;
}

JoinKey128 build_join_key(const std::vector<std::string_view>& row,
                          const std::vector<JoinBinding>& join_bindings) {
  JoinKey128 key;
  for (const auto& binding : join_bindings) {
    const std::string_view value = binding.index >= 0 ? row[binding.index] : std::string_view(binding.constant);
    key.low = XXH64(value.data(), value.size(), key.low ^ value.size());
    key.high = XXH64(value.data(), value.size(), key.high ^ 0x9e3779b97f4a7c15ULL ^ value.size());
  }
  return key;
}

JoinBinding resolve_join_binding(const std::vector<std::string>& proj_attrs,
                                 const std::string& prefix,
                                 const std::string& join_attr) {
  for (size_t i = 0; i < proj_attrs.size(); ++i) {
    if (prefix + "_" + proj_attrs[i] == join_attr) {
      return {static_cast<int>(i), ""};
    }
  }

  const std::string join_prefix = prefix + "_";
  if (join_attr.starts_with(join_prefix)) {
    return {-1, join_attr.substr(join_prefix.size())};
  }

  std::cerr << "Error: Join attribute " << join_attr << " not found in projected attributes." << std::endl;
  std::exit(1);
}

std::vector<JoinBinding> resolve_join_bindings(const std::vector<std::string>& proj_attrs,
                                               const std::string& prefix,
                                               const std::vector<std::string>& join_attrs) {
  std::vector<JoinBinding> bindings;
  bindings.reserve(join_attrs.size());
  for (const auto& join_attr : join_attrs) {
    bindings.push_back(resolve_join_binding(proj_attrs, prefix, join_attr));
  }
  return bindings;
}

static void append_joined_views(const JoinRowStore& left_rows,
                                std::size_t left_row_index,
                                const std::vector<std::string_view>& right_row,
                                bool build_side_is_left,
                                std::vector<std::string_view>& joined_row) {
  joined_row.clear();
  joined_row.reserve(left_rows.column_count + right_row.size());
  const std::size_t offset = left_row_index * left_rows.column_count;
  if (!build_side_is_left) {
    joined_row.insert(joined_row.end(), right_row.begin(), right_row.end());
  }
  for (std::size_t i = 0; i < left_rows.column_count; ++i) {
    joined_row.emplace_back(left_rows.values[offset + i]);
  }
  if (build_side_is_left) {
    joined_row.insert(joined_row.end(), right_row.begin(), right_row.end());
  }
}

BuiltJoinHashTable build_hash_table(SourceReader& reader,
                                    const std::vector<int>& projected_indeces,
                                    const std::vector<JoinBinding>& join_bindings,
                                    const std::string& input_path) {
  BuiltJoinHashTable table;
  table.rows.column_count = projected_indeces.size();
  RowHashSet unique_hashes;

  if (const auto estimated_rows = estimate_build_rows(reader, input_path)) {
    table.rows.values.reserve(estimated_cell_count(*estimated_rows, projected_indeces.size()));
    table.hash_table.reserve(*estimated_rows);
    unique_hashes.reserve(*estimated_rows);
  }

  std::vector<std::string_view> projected_row_views;
  projected_row_views.reserve(projected_indeces.size());

  RowView source_row;
  while (reader.next(source_row)) {
    project_row_into(source_row.fields, projected_indeces, projected_row_views);

    if (row_has_skip_value(projected_row_views)) {
      continue;
    }

    uint64_t hash = combined_hash_views(projected_row_views);
    if (!unique_hashes.insert(hash).second) {
      continue;
    }

    JoinKey128 key = build_join_key(projected_row_views, join_bindings);
    const std::size_t row_index = table.rows.append_row(projected_row_views);
    auto [it, inserted] = table.hash_table.try_emplace(key);
    it->second.push_back(row_index);
  }

  return table;
}


////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

int execute_complex(const fs::path& output_file_name,
                     const std::string& left_path,
                     const std::string& right_path,
                     const std::string& left_name,
                     const std::string& right_name,
                     const std::vector<std::string>& left_join_attrs,
                     const std::vector<std::string>& right_join_attrs,
                     const std::string& base_uri,
                     const std::vector<std::string>& projected_attributes_left,
                     const std::vector<std::string>& projected_attributes_right,
                     const std::vector<std::string>& s_content,
                     const std::vector<std::string>& p_content,
                     const std::vector<std::string>& o_content,
                     const std::unordered_map<std::string, std::string>& data_map) {
  // Setup
  RowHashSet unique_hashes;
  size_t triple_counter = 0;
  size_t write_cnt = 0;
  size_t buffer_limit = 20000;
  std::string buffered_res;
  std::string subject;
  std::string predicate;
  std::string object;
  std::string res;
  std::string subject_scratch;
  std::string predicate_scratch;
  std::string object_scratch;
  buffered_res.reserve(kOutputBufferReserve);
  subject.reserve(512);
  predicate.reserve(512);
  object.reserve(512);
  res.reserve(2048);
  subject_scratch.reserve(512);
  predicate_scratch.reserve(512);
  object_scratch.reserve(512);

  // Open output file
  create_parent_directories_if_needed(output_file_name);
  std::ofstream outputFile(output_file_name, std::ios::app);
  if (!outputFile) {
    std::cerr << "Error: Unable to open file for writing." << std::endl;
    std::exit(1);
  }

  //////////////////////////////////////////////////////////////////////

  // Open CSV files
  auto left_reader = create_source_reader(data_map, left_path);
  auto right_reader = create_source_reader(data_map, right_path);
  if (left_reader->header().empty() || right_reader->header().empty()) {
    return 0;
  }

  // Build header mappings for left and right files.
  auto [left_headers, left_header_idx] = build_header(left_reader->header(), left_name);
  auto [right_headers, right_header_idx] = build_header(right_reader->header(), right_name);

  auto left_proj_indices = get_projected_indices(projected_attributes_left, left_name, left_header_idx);
  auto right_proj_indices = get_projected_indices(projected_attributes_right, right_name, right_header_idx);

  std::vector<JoinBinding> left_join_bindings = resolve_join_bindings(projected_attributes_left, left_name, left_join_attrs);
  std::vector<JoinBinding> right_join_bindings = resolve_join_bindings(projected_attributes_right, right_name, right_join_attrs);

  //////////////////////////////////////////////////////////////////////////////////////////////////

  const bool build_right = should_build_right_side(*left_reader, *right_reader, left_path, right_path,
                                                   left_proj_indices.size(), right_proj_indices.size());
  SourceReader& build_reader = build_right ? *right_reader : *left_reader;
  SourceReader& probe_reader = build_right ? *left_reader : *right_reader;
  const std::vector<int>& build_proj_indices = build_right ? right_proj_indices : left_proj_indices;
  const std::vector<int>& probe_proj_indices = build_right ? left_proj_indices : right_proj_indices;
  const std::vector<JoinBinding>& build_join_bindings = build_right ? right_join_bindings : left_join_bindings;
  const std::vector<JoinBinding>& probe_join_bindings = build_right ? left_join_bindings : right_join_bindings;
  const std::string& build_path = build_right ? right_path : left_path;
  const std::string& probe_path = build_right ? left_path : right_path;

  // Build hash table from the smaller hinted side when available.
  auto hash_table = build_hash_table(build_reader, build_proj_indices, build_join_bindings, build_path);

  //////////////////////////////////////////////////////////////////////////////////////////////////
  // Prepare joined headers for output.
  std::vector<std::string> joined_headers;
  for (const auto& attr : projected_attributes_left) {
    joined_headers.push_back(left_name + "_" + attr);
  }
  for (const auto& attr : projected_attributes_right) {
    joined_headers.push_back(right_name + "_" + attr);
  }
  const auto typed_columns = joined_typed_columns(left_path, left_name, projected_attributes_left,
                                                  right_path, right_name, projected_attributes_right);
  CompiledComplexRenderPlan render_plan =
      compile_complex_render_plan(joined_headers, base_uri, s_content, p_content, o_content, nullptr,
                                  typed_columns ? &*typed_columns : nullptr);
  std::unordered_map<std::string, std::string> row_map;
  if (render_plan.needs_row_map) {
    initialize_row_map(row_map, joined_headers);
  }

  // Process probe file
  std::vector<std::string_view> projected_row;
  projected_row.reserve(probe_proj_indices.size());
  std::vector<std::string_view> joined_row;
  joined_row.reserve(joined_headers.size());
  int line_count = 0;
  RowView source_row;
  while (probe_reader.next(source_row)) {
    line_count++;
    project_row_into(source_row.fields, probe_proj_indices, projected_row);

    // Check for unwanted values
    if (row_has_skip_value(projected_row)) {
      continue;
    }

    // Eliminate duplicates using hash
    uint64_t hash = combined_hash_views(projected_row);
    if (!unique_hashes.insert(hash).second) {
      continue;
    }

    JoinKey128 key = build_join_key(projected_row, probe_join_bindings);
    auto matching_rows = hash_table.hash_table.find(key);
    if (matching_rows == hash_table.hash_table.end()) {
      continue;
    }

    for (std::size_t left_row_index : matching_rows->second) {
      // Combine left and right filtered rows
      append_joined_views(hash_table.rows, left_row_index, projected_row, !build_right, joined_row);

      // Generate triple
      if (render_plan.needs_row_map) {
        update_row_map(row_map, joined_headers, joined_row);
      }

      std::string s_function_value;
      std::string p_function_value;
      std::string o_function_value;
      if (render_plan.has_object_condition &&
          handle_function_call(render_plan.object.content[5], line_count, probe_path, row_map) != "true") {
        continue;
      }
      reset_complex_term_cache(render_plan);

      ////// CREATE //////
      try {
        if (!render_cached_runtime_term(render_plan.subject, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.subject_cache_id, render_plan.term_cache_entries,
                                        subject, subject_scratch, s_function_value) ||
            !render_cached_runtime_term(render_plan.predicate, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.predicate_cache_id, render_plan.term_cache_entries,
                                        predicate, predicate_scratch, p_function_value) ||
            !render_cached_runtime_term(render_plan.object, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.object_cache_id, render_plan.term_cache_entries,
                                        object, object_scratch, o_function_value)) {
          continue;
        }
      } catch (const std::runtime_error& e) {
        if (continue_on_error == false) {
          std::cout << e.what() << std::endl;
          std::exit(1);
        } else {
          continue;
        }
      }

      format_statement_into(subject, predicate, object, res);
      triple_counter++;

      buffered_res += res;
      write_cnt++;

      if (write_cnt == buffer_limit) {
        write_cnt = 0;
        ////// SERIALIZE //////
        outputFile << buffered_res;
        buffered_res = "";
      }
    }
  }

  ////// SERIALIZE //////
  outputFile << buffered_res;

  return triple_counter;
}
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

std::unordered_set<std::string> execute_complex_dependent(const fs::path& output_file_name,
                                                          const std::string& left_path,
                                                          const std::string& right_path,
                                                          const std::string& left_name,
                                                          const std::string& right_name,
                                                          const std::vector<std::string>& left_join_attrs,
                                                          const std::vector<std::string>& right_join_attrs,
                                                          const std::string& base_uri,
                                                          const std::vector<std::string>& projected_attributes_left,
                                                          const std::vector<std::string>& projected_attributes_right,
                                                          const std::vector<std::string>& s_content,
                                                          const std::vector<std::string>& p_content,
                                                          const std::vector<std::string>& o_content,
                                                          std::unordered_set<std::string>& unique_triple,
                                                          const std::unordered_map<std::string, std::string>& data_map) {
  // Setup
  RowHashSet unique_hashes;
  std::string subject;
  std::string predicate;
  std::string object;
  std::string res;
  std::string subject_scratch;
  std::string predicate_scratch;
  std::string object_scratch;
  subject.reserve(512);
  predicate.reserve(512);
  object.reserve(512);
  res.reserve(2048);
  subject_scratch.reserve(512);
  predicate_scratch.reserve(512);
  object_scratch.reserve(512);

  //////////////////////////////////////////////////////////////////////
  // Open CSV files
  auto left_reader = create_source_reader(data_map, left_path);
  auto right_reader = create_source_reader(data_map, right_path);
  if (left_reader->header().empty() || right_reader->header().empty()) {
    return unique_triple;
  }

  // Build header mappings for left and right files.
  auto [left_headers, left_header_idx] = build_header(left_reader->header(), left_name);
  auto [right_headers, right_header_idx] = build_header(right_reader->header(), right_name);

  auto left_proj_indices = get_projected_indices(projected_attributes_left, left_name, left_header_idx);
  auto right_proj_indices = get_projected_indices(projected_attributes_right, right_name, right_header_idx);

  std::vector<JoinBinding> left_join_bindings = resolve_join_bindings(projected_attributes_left, left_name, left_join_attrs);
  std::vector<JoinBinding> right_join_bindings = resolve_join_bindings(projected_attributes_right, right_name, right_join_attrs);

  //////////////////////////////////////////////////////////////////////////////////////////////////

  const bool build_right = should_build_right_side(*left_reader, *right_reader, left_path, right_path,
                                                   left_proj_indices.size(), right_proj_indices.size());
  SourceReader& build_reader = build_right ? *right_reader : *left_reader;
  SourceReader& probe_reader = build_right ? *left_reader : *right_reader;
  const std::vector<int>& build_proj_indices = build_right ? right_proj_indices : left_proj_indices;
  const std::vector<int>& probe_proj_indices = build_right ? left_proj_indices : right_proj_indices;
  const std::vector<JoinBinding>& build_join_bindings = build_right ? right_join_bindings : left_join_bindings;
  const std::vector<JoinBinding>& probe_join_bindings = build_right ? left_join_bindings : right_join_bindings;
  const std::string& build_path = build_right ? right_path : left_path;
  const std::string& probe_path = build_right ? left_path : right_path;

  // Build hash table from the smaller hinted side when available.
  auto hash_table = build_hash_table(build_reader, build_proj_indices, build_join_bindings, build_path);

  //////////////////////////////////////////////////////////////////////////////////////////////////

  // Prepare joined headers for output.
  std::vector<std::string> joined_headers;
  for (const auto& attr : projected_attributes_left) {
    joined_headers.push_back(left_name + "_" + attr);
  }
  for (const auto& attr : projected_attributes_right) {
    joined_headers.push_back(right_name + "_" + attr);
  }
  const auto typed_columns = joined_typed_columns(left_path, left_name, projected_attributes_left,
                                                  right_path, right_name, projected_attributes_right);
  CompiledComplexRenderPlan render_plan =
      compile_complex_render_plan(joined_headers, base_uri, s_content, p_content, o_content, nullptr,
                                  typed_columns ? &*typed_columns : nullptr);
  std::unordered_map<std::string, std::string> row_map;
  if (render_plan.needs_row_map) {
    initialize_row_map(row_map, joined_headers);
  }

  // Process probe file
  std::vector<std::string_view> projected_row;
  projected_row.reserve(probe_proj_indices.size());
  std::vector<std::string_view> joined_row;
  joined_row.reserve(joined_headers.size());
  int line_count = 0;
  RowView source_row;
  while (probe_reader.next(source_row)) {
    line_count++;
    project_row_into(source_row.fields, probe_proj_indices, projected_row);

    // Check for unwanted values
    if (row_has_skip_value(projected_row)) {
      continue;
    }

    // Eliminate duplicates using hash
    uint64_t hash = combined_hash_views(projected_row);
    if (!unique_hashes.insert(hash).second) {
      continue;
    }

    JoinKey128 key = build_join_key(projected_row, probe_join_bindings);
    auto matching_rows = hash_table.hash_table.find(key);
    if (matching_rows == hash_table.hash_table.end()) {
      continue;
    }

    for (std::size_t left_row_index : matching_rows->second) {
      // Combine left and right filtered rows
      append_joined_views(hash_table.rows, left_row_index, projected_row, !build_right, joined_row);

      if (render_plan.needs_row_map) {
        update_row_map(row_map, joined_headers, joined_row);
      }

      std::string s_function_value;
      std::string p_function_value;
      std::string o_function_value;
      if (render_plan.has_object_condition &&
          handle_function_call(render_plan.object.content[5], line_count, probe_path, row_map) != "true") {
        continue;
      }
      reset_complex_term_cache(render_plan);

      try {
        if (!render_cached_runtime_term(render_plan.subject, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.subject_cache_id, render_plan.term_cache_entries,
                                        subject, subject_scratch, s_function_value) ||
            !render_cached_runtime_term(render_plan.predicate, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.predicate_cache_id, render_plan.term_cache_entries,
                                        predicate, predicate_scratch, p_function_value) ||
            !render_cached_runtime_term(render_plan.object, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.object_cache_id, render_plan.term_cache_entries,
                                        object, object_scratch, o_function_value)) {
          continue;
        }
      } catch (const std::runtime_error& e) {
        if (continue_on_error == false) {
          std::cout << e.what() << std::endl;
          std::exit(1);
        } else {
          continue;
        }
      }

      format_statement_into(subject, predicate, object, res);

      unique_triple.insert(res);
    }
  }
  return unique_triple;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

int execute_complex_with_graph(const fs::path& output_file_name,
                               const std::string& left_path, const std::string& right_path,
                               const std::string& left_name,
                               const std::string& right_name,
                               const std::vector<std::string>& left_join_attrs,
                               const std::vector<std::string>& right_join_attrs,
                               const std::string& base_uri,
                               const std::vector<std::string>& projected_attributes_left,
                               const std::vector<std::string>& projected_attributes_right,
                               const std::vector<std::string>& s_content,
                               const std::vector<std::string>& p_content,
                               const std::vector<std::string>& o_content,
                               const std::vector<std::string>& g_content,
                               const std::unordered_map<std::string, std::string>& data_map) {
  // Setup
  RowHashSet unique_hashes;
  size_t triple_counter = 0;

  size_t write_cnt = 0;
  size_t buffer_limit = 20000;
  std::string buffered_res;
  std::string subject;
  std::string predicate;
  std::string object;
  std::string graph;
  std::string res;
  std::string subject_scratch;
  std::string predicate_scratch;
  std::string object_scratch;
  std::string graph_scratch;
  buffered_res.reserve(kOutputBufferReserve);
  subject.reserve(512);
  predicate.reserve(512);
  object.reserve(512);
  graph.reserve(512);
  res.reserve(2048);
  subject_scratch.reserve(512);
  predicate_scratch.reserve(512);
  object_scratch.reserve(512);
  graph_scratch.reserve(512);

  // Open output file
  create_parent_directories_if_needed(output_file_name);
  std::ofstream outputFile(output_file_name, std::ios::app);
  if (!outputFile) {
    std::cerr << "Error: Unable to open file for writing." << std::endl;
    std::exit(1);
  }

  //////////////////////////////////////////////////////////////////////
  // Open CSV files
  auto left_reader = create_source_reader(data_map, left_path);
  auto right_reader = create_source_reader(data_map, right_path);
  if (left_reader->header().empty() || right_reader->header().empty()) {
    return 0;
  }

  // Build header mappings for left and right files.
  auto [left_headers, left_header_idx] = build_header(left_reader->header(), left_name);
  auto [right_headers, right_header_idx] = build_header(right_reader->header(), right_name);

  auto left_proj_indices = get_projected_indices(projected_attributes_left, left_name, left_header_idx);
  auto right_proj_indices = get_projected_indices(projected_attributes_right, right_name, right_header_idx);

  std::vector<JoinBinding> left_join_bindings = resolve_join_bindings(projected_attributes_left, left_name, left_join_attrs);
  std::vector<JoinBinding> right_join_bindings = resolve_join_bindings(projected_attributes_right, right_name, right_join_attrs);

  //////////////////////////////////////////////////////////////////////////////////////////////////

  const bool build_right = should_build_right_side(*left_reader, *right_reader, left_path, right_path,
                                                   left_proj_indices.size(), right_proj_indices.size());
  SourceReader& build_reader = build_right ? *right_reader : *left_reader;
  SourceReader& probe_reader = build_right ? *left_reader : *right_reader;
  const std::vector<int>& build_proj_indices = build_right ? right_proj_indices : left_proj_indices;
  const std::vector<int>& probe_proj_indices = build_right ? left_proj_indices : right_proj_indices;
  const std::vector<JoinBinding>& build_join_bindings = build_right ? right_join_bindings : left_join_bindings;
  const std::vector<JoinBinding>& probe_join_bindings = build_right ? left_join_bindings : right_join_bindings;
  const std::string& build_path = build_right ? right_path : left_path;
  const std::string& probe_path = build_right ? left_path : right_path;

  // Build hash table from the smaller hinted side when available.
  auto hash_table = build_hash_table(build_reader, build_proj_indices, build_join_bindings, build_path);

  //////////////////////////////////////////////////////////////////////////////////////////////////
  // Prepare joined headers for output.
  std::vector<std::string> joined_headers;
  for (const auto& attr : projected_attributes_left) {
    joined_headers.push_back(left_name + "_" + attr);
  }
  for (const auto& attr : projected_attributes_right) {
    joined_headers.push_back(right_name + "_" + attr);
  }
  const auto typed_columns = joined_typed_columns(left_path, left_name, projected_attributes_left,
                                                  right_path, right_name, projected_attributes_right);
  CompiledComplexRenderPlan render_plan =
      compile_complex_render_plan(joined_headers, base_uri, s_content, p_content, o_content, &g_content,
                                  typed_columns ? &*typed_columns : nullptr);
  std::unordered_map<std::string, std::string> row_map;
  if (render_plan.needs_row_map) {
    initialize_row_map(row_map, joined_headers);
  }

  // Process probe file
  std::vector<std::string_view> projected_row;
  projected_row.reserve(probe_proj_indices.size());
  std::vector<std::string_view> joined_row;
  joined_row.reserve(joined_headers.size());
  int line_count = 0;
  RowView source_row;
  while (probe_reader.next(source_row)) {
    line_count++;
    project_row_into(source_row.fields, probe_proj_indices, projected_row);

    // Check for unwanted values
    if (row_has_skip_value(projected_row)) {
      continue;
    }

    // Eliminate duplicates using hash
    uint64_t hash = combined_hash_views(projected_row);
    if (!unique_hashes.insert(hash).second) {
      continue;
    }

    JoinKey128 key = build_join_key(projected_row, probe_join_bindings);
    auto matching_rows = hash_table.hash_table.find(key);
    if (matching_rows == hash_table.hash_table.end()) {
      continue;
    }

    for (std::size_t left_row_index : matching_rows->second) {
      // Combine left and right filtered rows
      append_joined_views(hash_table.rows, left_row_index, projected_row, !build_right, joined_row);

      ////// CREATE //////
      if (render_plan.needs_row_map) {
        update_row_map(row_map, joined_headers, joined_row);
      }

      std::string s_function_value;
      std::string p_function_value;
      std::string o_function_value;
      std::string g_function_value;
      if (render_plan.has_object_condition &&
          handle_function_call(render_plan.object.content[5], line_count, probe_path, row_map) != "true") {
        continue;
      }
      reset_complex_term_cache(render_plan);

      try {
        if (!render_cached_runtime_term(render_plan.subject, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.subject_cache_id, render_plan.term_cache_entries,
                                        subject, subject_scratch, s_function_value) ||
            !render_cached_runtime_term(render_plan.predicate, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.predicate_cache_id, render_plan.term_cache_entries,
                                        predicate, predicate_scratch, p_function_value) ||
            !render_cached_runtime_term(render_plan.object, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.object_cache_id, render_plan.term_cache_entries,
                                        object, object_scratch, o_function_value) ||
            !render_cached_runtime_term(render_plan.graph, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.graph_cache_id, render_plan.term_cache_entries,
                                        graph, graph_scratch, g_function_value)) {
          continue;
        }
      } catch (const std::runtime_error& e) {
        if (continue_on_error == false) {
          std::cout << e.what() << std::endl;
          std::exit(1);
        } else {
          continue;
        }
      }

      format_statement_into(subject, predicate, object, graph, res);
      triple_counter++;

      buffered_res += res;
      write_cnt++;

      if (write_cnt == buffer_limit) {
        write_cnt = 0;
        ////// SERIALIZE //////
        outputFile << buffered_res;
        buffered_res = "";
      }
    }
  }
  ////// SERIALIZE //////
  outputFile << buffered_res;

  return triple_counter;
}

//////////////////////////////////////////////////////////////

std::unordered_set<std::string> execute_complex_with_graph_dependent(const fs::path& output_file_name,
                                                                     const std::string& left_path,
                                                                     const std::string& right_path,
                                                                     const std::string& left_name,
                                                                     const std::string& right_name,
                                                                     const std::vector<std::string>& left_join_attrs,
                                                                     const std::vector<std::string>& right_join_attrs,
                                                                     const std::string& base_uri,
                                                                     const std::vector<std::string>& projected_attributes_left,
                                                                     const std::vector<std::string>& projected_attributes_right,
                                                                     const std::vector<std::string>& s_content,
                                                                     const std::vector<std::string>& p_content,
                                                                     const std::vector<std::string>& o_content,
                                                                     const std::vector<std::string>& g_content,
                                                                     std::unordered_set<std::string>& unique_triple,
                                                                     const std::unordered_map<std::string, std::string>& data_map) {
  // Setup
  RowHashSet unique_hashes;
  std::string subject;
  std::string predicate;
  std::string object;
  std::string graph;
  std::string res;
  std::string subject_scratch;
  std::string predicate_scratch;
  std::string object_scratch;
  std::string graph_scratch;
  subject.reserve(512);
  predicate.reserve(512);
  object.reserve(512);
  graph.reserve(512);
  res.reserve(2048);
  subject_scratch.reserve(512);
  predicate_scratch.reserve(512);
  object_scratch.reserve(512);
  graph_scratch.reserve(512);

  //////////////////////////////////////////////////////////////////////
  // Open CSV files
  auto left_reader = create_source_reader(data_map, left_path);
  auto right_reader = create_source_reader(data_map, right_path);
  if (left_reader->header().empty() || right_reader->header().empty()) {
    return unique_triple;
  }

  // Build header mappings for left and right files.
  auto [left_headers, left_header_idx] = build_header(left_reader->header(), left_name);
  auto [right_headers, right_header_idx] = build_header(right_reader->header(), right_name);

  auto left_proj_indices = get_projected_indices(projected_attributes_left, left_name, left_header_idx);
  auto right_proj_indices = get_projected_indices(projected_attributes_right, right_name, right_header_idx);

  std::vector<JoinBinding> left_join_bindings = resolve_join_bindings(projected_attributes_left, left_name, left_join_attrs);
  std::vector<JoinBinding> right_join_bindings = resolve_join_bindings(projected_attributes_right, right_name, right_join_attrs);

  //////////////////////////////////////////////////////////////////////////////////////////////////

  const bool build_right = should_build_right_side(*left_reader, *right_reader, left_path, right_path,
                                                   left_proj_indices.size(), right_proj_indices.size());
  SourceReader& build_reader = build_right ? *right_reader : *left_reader;
  SourceReader& probe_reader = build_right ? *left_reader : *right_reader;
  const std::vector<int>& build_proj_indices = build_right ? right_proj_indices : left_proj_indices;
  const std::vector<int>& probe_proj_indices = build_right ? left_proj_indices : right_proj_indices;
  const std::vector<JoinBinding>& build_join_bindings = build_right ? right_join_bindings : left_join_bindings;
  const std::vector<JoinBinding>& probe_join_bindings = build_right ? left_join_bindings : right_join_bindings;
  const std::string& build_path = build_right ? right_path : left_path;
  const std::string& probe_path = build_right ? left_path : right_path;

  // Build hash table from the smaller hinted side when available.
  auto hash_table = build_hash_table(build_reader, build_proj_indices, build_join_bindings, build_path);

  //////////////////////////////////////////////////////////////////////////////////////////////////

  // Prepare joined headers for output.
  std::vector<std::string> joined_headers;
  for (const auto& attr : projected_attributes_left) {
    joined_headers.push_back(left_name + "_" + attr);
  }
  for (const auto& attr : projected_attributes_right) {
    joined_headers.push_back(right_name + "_" + attr);
  }
  const auto typed_columns = joined_typed_columns(left_path, left_name, projected_attributes_left,
                                                  right_path, right_name, projected_attributes_right);
  CompiledComplexRenderPlan render_plan =
      compile_complex_render_plan(joined_headers, base_uri, s_content, p_content, o_content, &g_content,
                                  typed_columns ? &*typed_columns : nullptr);
  std::unordered_map<std::string, std::string> row_map;
  if (render_plan.needs_row_map) {
    initialize_row_map(row_map, joined_headers);
  }

  // Process probe file
  std::vector<std::string_view> projected_row;
  projected_row.reserve(probe_proj_indices.size());
  std::vector<std::string_view> joined_row;
  joined_row.reserve(joined_headers.size());
  int line_count = 0;
  RowView source_row;
  while (probe_reader.next(source_row)) {
    line_count++;
    project_row_into(source_row.fields, probe_proj_indices, projected_row);

    // Check for unwanted values
    if (row_has_skip_value(projected_row)) {
      continue;
    }

    // Eliminate duplicates using hash
    uint64_t hash = combined_hash_views(projected_row);
    if (!unique_hashes.insert(hash).second) {
      continue;
    }

    JoinKey128 key = build_join_key(projected_row, probe_join_bindings);
    auto matching_rows = hash_table.hash_table.find(key);
    if (matching_rows == hash_table.hash_table.end()) {
      continue;
    }

    for (std::size_t left_row_index : matching_rows->second) {
      // Combine left and right filtered rows
      append_joined_views(hash_table.rows, left_row_index, projected_row, !build_right, joined_row);

      ////// CREATE //////
      if (render_plan.needs_row_map) {
        update_row_map(row_map, joined_headers, joined_row);
      }

      std::string s_function_value;
      std::string p_function_value;
      std::string o_function_value;
      std::string g_function_value;
      if (render_plan.has_object_condition &&
          handle_function_call(render_plan.object.content[5], line_count, probe_path, row_map) != "true") {
        continue;
      }
      reset_complex_term_cache(render_plan);

      try {
        if (!render_cached_runtime_term(render_plan.subject, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.subject_cache_id, render_plan.term_cache_entries,
                                        subject, subject_scratch, s_function_value) ||
            !render_cached_runtime_term(render_plan.predicate, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.predicate_cache_id, render_plan.term_cache_entries,
                                        predicate, predicate_scratch, p_function_value) ||
            !render_cached_runtime_term(render_plan.object, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.object_cache_id, render_plan.term_cache_entries,
                                        object, object_scratch, o_function_value) ||
            !render_cached_runtime_term(render_plan.graph, line_count, probe_path, joined_row, base_uri, row_map,
                                        render_plan.graph_cache_id, render_plan.term_cache_entries,
                                        graph, graph_scratch, g_function_value)) {
          continue;
        }
      } catch (const std::runtime_error& e) {
        if (continue_on_error == false) {
          std::cout << e.what() << std::endl;
          std::exit(1);
        } else {
          continue;
        }
      }

      format_statement_into(subject, predicate, object, graph, res);

      unique_triple.insert(res);
    }
  }
  return unique_triple;
}

//////////////////////////////////////////////////////////////
size_t execute_standalone_complex_plan(const ComplexPlan& info, const std::unordered_map<std::string, std::string>& data_map) {
  size_t generated_triple = 0;

  try {
    if (!info.generate_graph) {
      // handle without graph //
      // Check if all entrries are constant
      if (info.s_content[1] == "constant" && info.p_content[1] == "constant" && info.o_content[1] == "constant") {
        handle_constant(info.s_content, info.p_content, info.o_content, info.g_content, info.output_file_name);
        generated_triple = 1;

      } else if (info.s_content[1] == "preformatted" && info.p_content[1] == "preformatted" && info.o_content[1] == "preformatted") {
        handle_constant_preformatted(info.s_content, info.p_content, info.o_content, info.g_content, info.output_file_name);
        generated_triple = 1;
      } else {
        generated_triple = execute_complex(info.output_file_name, info.left_path, info.right_path, info.left_name, info.right_name, info.left_join_attrs, info.right_join_attrs, info.base_uri,
                                           info.projected_attributes_left, info.projected_attributes_right, info.s_content, info.p_content, info.o_content, data_map);
      }
    } else {
      // Handle with graph
      if (info.s_content[1] == "constant" && info.p_content[1] == "constant" && info.o_content[1] == "constant" && info.g_content[1] == "constant") {
        handle_constant(info.s_content, info.p_content, info.o_content, info.g_content, info.output_file_name);
        generated_triple = 1;
      } else if (info.s_content[1] == "preformatted" && info.p_content[1] == "preformatted" && info.o_content[1] == "preformatted" && info.g_content[1] == "preformatted") {
        handle_constant_preformatted(info.s_content, info.p_content, info.o_content, info.g_content, info.output_file_name);
        generated_triple = 1;
      } else {
        // If not constant handle normal
        generated_triple = execute_complex_with_graph(info.output_file_name, info.left_path, info.right_path, info.left_name, info.right_name, info.left_join_attrs, info.right_join_attrs, info.base_uri,
                                                      info.projected_attributes_left, info.projected_attributes_right, info.s_content, info.p_content, info.o_content, info.g_content, data_map);
      }
    }
  } catch (const std::runtime_error& e) {
    if (continue_on_error == false) {
      throw;
    }
  } catch (...) {
    throw std::runtime_error("Unknown exception caught while executing complex mapping.");
  }

  return generated_triple;
}

std::unordered_set<std::string> execute_dependent_complex_plan(const ComplexPlan& info, std::unordered_set<std::string>& unique_triple, const std::unordered_map<std::string, std::string>& data_map) {
  try {
    if (!info.generate_graph) {
      // handle without graph //
      // Check if all entrries are constant
      if (info.s_content[1] == "constant" && info.p_content[1] == "constant" && info.o_content[1] == "constant") {
        handle_constant(info.s_content, info.p_content, info.o_content, info.g_content, info.output_file_name);
      } else if (info.s_content[1] == "preformatted" && info.p_content[1] == "preformatted" && info.o_content[1] == "preformatted") {
        handle_constant_preformatted_dependent(info.s_content, info.p_content, info.o_content, info.g_content, info.output_file_name, unique_triple);
      } else {
        unique_triple = execute_complex_dependent(info.output_file_name, info.left_path, info.right_path, info.left_name, info.right_name, info.left_join_attrs, info.right_join_attrs, info.base_uri,
                                                  info.projected_attributes_left, info.projected_attributes_right, info.s_content, info.p_content, info.o_content, unique_triple, data_map);
      }
    } else {
      // Handle with graph //
      if (info.s_content[1] == "constant" && info.p_content[1] == "constant" && info.o_content[1] == "constant" && info.g_content[1] == "constant") {
        handle_constant(info.s_content, info.p_content, info.o_content, info.g_content, info.output_file_name);
      } else if (info.s_content[1] == "preformatted" && info.p_content[1] == "preformatted" && info.o_content[1] == "preformatted") {
        handle_constant_preformatted_dependent(info.s_content, info.p_content, info.o_content, info.g_content, info.output_file_name, unique_triple);
      } else {
        unique_triple = execute_complex_with_graph_dependent(info.output_file_name, info.left_path, info.right_path, info.left_name, info.right_name, info.left_join_attrs, info.right_join_attrs, info.base_uri,
                                                             info.projected_attributes_left, info.projected_attributes_right, info.s_content, info.p_content, info.o_content, info.g_content, unique_triple, data_map);
      }
    }
  } catch (const std::runtime_error& e) {
    if (continue_on_error == false) {
      throw;
    }
  } catch (...) {
    throw std::runtime_error("Unknown exception caught while executing dependent complex mapping.");
  }

  return unique_triple;
}
