#pragma once

#include <optional>
#include <unordered_set>
#include <string>
#include <vector>

#include "term_cache.h"
#include "term_program.h"

struct CompiledComplexRenderPlan {
  CompiledRuntimeTerm subject;
  CompiledRuntimeTerm predicate;
  CompiledRuntimeTerm object;
  CompiledRuntimeTerm graph;
  int subject_cache_id = -1;
  int predicate_cache_id = -1;
  int object_cache_id = -1;
  int graph_cache_id = -1;
  std::vector<TermCacheEntry> term_cache_entries;
  bool has_graph = false;
  bool needs_row_map = false;
  bool has_object_condition = false;
};

CompiledComplexRenderPlan compile_complex_render_plan(const std::vector<std::string>& joined_headers,
                                                      const std::string& base_uri,
                                                      const std::vector<std::string>& s_content,
                                                      const std::vector<std::string>& p_content,
                                                      const std::vector<std::string>& o_content,
                                                      const std::vector<std::string>* g_content = nullptr,
                                                      const std::unordered_set<std::string>* typed_columns = nullptr);

// The attributes of the joined header with values of a natural datatype, or
// nothing if neither source knows the datatypes of its values. Every attribute
// of a source that does not know them counts as typed, so the datatype of its
// values is inferred from the lexical form as before.
std::optional<std::unordered_set<std::string>> joined_typed_columns(
    const std::string& left_path,
    const std::string& left_name,
    const std::vector<std::string>& left_attributes,
    const std::string& right_path,
    const std::string& right_name,
    const std::vector<std::string>& right_attributes);
