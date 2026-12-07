#include "pipeline.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "json_preprocessor.h"
#include "json_source_reader.h"
#include "null_values.h"
#include "physical_plan.h"
#include "source_reader_factory.h"

std::string parse_rdf_string(const std::string& rdf_mapping);
std::string normalize_rml_mapping_string(const std::string& input_rdf_mapping, int bn_number);
std::string resolve_rml_functions_string(const std::string& input_rdf_mapping);
std::string create_relational_algebra_string(const std::string& rml_input, bool natural_datatypes);
std::string get_ra_sources_string(const std::string& ra_text);
std::vector<PlanPartition> create_plan_partitions(const std::string& ra_text,
                                                  const std::string& base_uris_text,
                                                  const std::string& default_base_uri,
                                                  const std::string& output_file_path,
                                                  const std::string& continue_on_error,
                                                  bool materialize_constants,
                                                  bool heuristic_ordering,
                                                  bool can_order);
std::string execute_physical_plan_partitions(const std::vector<PlanPartition>& partitions,
                                             const std::string& mode,
                                             const std::string& output_file_path,
                                             bool keep_in_memory,
                                             const std::unordered_map<std::string, std::string>& data_map);

namespace {

constexpr int kBlankNodeSeed = 58932;
constexpr const char* kContinueOnError = "false";

using IteratorConfig = std::map<std::string, std::string>;
using IteratorMap = std::map<std::string, IteratorConfig>;
using RuntimeSourceMap = std::unordered_map<std::string, std::string>;

using NullValueMap = std::unordered_map<std::string, std::vector<std::string>>;

struct RuntimePlan {
  std::string ra;
  std::vector<IteratorMap> iterators;
  std::vector<std::string> base_uris;
  NullValueMap null_values;
};

std::string read_text_file(const std::filesystem::path& path) {
  std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("Could not open file: " + path.string());
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

std::string read_mapping_source(const Options& options) {
  const auto& source = options.mapping_source;
  if (options.mapping_source_is_string) {
    return source;
  }
  std::error_code ec;
  if (std::filesystem::is_regular_file(source, ec)) {
    return read_text_file(source);
  }
  return source;
}

std::filesystem::path mapping_base_dir(const Options& options) {
  const auto& source = options.mapping_source;
  if (options.mapping_source_is_string) {
    return std::filesystem::current_path();
  }
  std::error_code ec;
  if (std::filesystem::is_regular_file(source, ec)) {
    auto parent = std::filesystem::path(source).parent_path();
    return parent.empty() ? std::filesystem::current_path() : std::filesystem::absolute(parent);
  }
  return std::filesystem::current_path();
}

std::vector<std::string> split(const std::string& value, const std::string& delimiter) {
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (true) {
    std::size_t pos = value.find(delimiter, start);
    if (pos == std::string::npos) {
      parts.push_back(value.substr(start));
      break;
    }
    parts.push_back(value.substr(start, pos - start));
    start = pos + delimiter.size();
  }
  return parts;
}

std::string trim(const std::string& value) {
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    return "";
  }
  const auto last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

std::string join(const std::vector<std::string>& values, const std::string& delimiter) {
  std::ostringstream output;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      output << delimiter;
    }
    output << values[i];
  }
  return output.str();
}

std::vector<std::string> non_empty_lines(const std::string& value) {
  std::vector<std::string> lines;
  std::istringstream input(value);
  std::string line;
  while (std::getline(input, line)) {
    line = trim(line);
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  return lines;
}

std::vector<std::string> raw_non_empty_lines(const std::string& value) {
  std::vector<std::string> lines;
  std::istringstream input(value);
  std::string line;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  return lines;
}

std::vector<std::string> get_object(const std::vector<std::string>& lines,
                                    const std::string& subject,
                                    const std::string& predicate) {
  std::vector<std::string> result;
  for (const auto& line : lines) {
    auto triple = split(line, "|||");
    if (triple.size() == 3 && triple[0] == subject && triple[1] == predicate) {
      result.push_back(triple[2]);
    }
  }
  return result;
}

std::vector<std::string> get_subject(const std::vector<std::string>& lines,
                                     const std::string& predicate,
                                     const std::string& object) {
  std::vector<std::string> result;
  for (const auto& line : lines) {
    auto triple = split(line, "|||");
    if (triple.size() == 3 && triple[1] == predicate && triple[2] == object) {
      result.push_back(triple[0]);
    }
  }
  return result;
}

std::vector<std::pair<std::string, std::string>> get_all_predicates_objects(
    const std::vector<std::string>& lines,
    const std::string& subject) {
  std::vector<std::pair<std::string, std::string>> result;
  for (const auto& line : lines) {
    auto triple = split(line, "|||");
    if (triple.size() == 3 && triple[0] == subject) {
      result.emplace_back(triple[1], triple[2]);
    }
  }
  return result;
}

void set_object(std::vector<std::string>& lines,
                const std::string& subject,
                const std::string& predicate,
                const std::string& object) {
  for (auto& line : lines) {
    auto triple = split(line, "|||");
    if (triple.size() == 3 && triple[0] == subject && triple[1] == predicate) {
      triple[2] = object;
      line = join(triple, "|||");
      return;
    }
  }
}

std::string canonicalize_mapping_term(const std::string& value) {
  constexpr std::string_view old_rml = "http://semweb.mmlab.be/ns/rml#";
  constexpr std::string_view rr = "http://www.w3.org/ns/r2rml#";
  constexpr std::string_view old_ql = "http://semweb.mmlab.be/ns/ql#";
  constexpr std::string_view new_rml = "http://w3id.org/rml/";

  if (value.rfind(old_rml, 0) == 0) {
    return std::string(new_rml) + value.substr(old_rml.size());
  }
  if (value.rfind(rr, 0) == 0) {
    return std::string(new_rml) + value.substr(rr.size());
  }
  if (value.rfind(old_ql, 0) == 0) {
    return std::string(new_rml) + value.substr(old_ql.size());
  }
  return value;
}

bool uses_legacy_vocabulary(const std::string& rml_string) {
  return rml_string.find("http://semweb.mmlab.be/ns/rml#") != std::string::npos ||
         rml_string.find("http://www.w3.org/ns/r2rml#") != std::string::npos;
}

bool is_source_path_predicate(const std::string& predicate) {
  return predicate == "http://w3id.org/rml/source" ||
         predicate == "http://w3id.org/rml/path";
}

bool is_sd_name_predicate(const std::string& predicate) {
  return predicate == "https://w3id.org/okn/o/sd#name" ||
         predicate == "http://w3id.org/okn/o/sd#name" ||
         predicate == "http://schema.org/name" ||
         predicate == "https://schema.org/name";
}

bool is_relative_source_path(const std::string& value) {
  if (value.empty()) {
    return false;
  }
  if (value.find("://") != std::string::npos) {
    return false;
  }
  return std::filesystem::path(value).is_relative();
}

std::string resolve_relative_source_path(const std::filesystem::path& base_dir,
                                         const std::string& value) {
  const auto source_path = std::filesystem::path(value);
  const auto mapping_relative = (base_dir / source_path).lexically_normal();
  std::error_code ec;
  if (std::filesystem::exists(mapping_relative, ec)) {
    return mapping_relative.string();
  }

  ec.clear();
  const auto cwd_relative = (std::filesystem::current_path(ec) / source_path).lexically_normal();
  if (!ec && std::filesystem::exists(cwd_relative, ec)) {
    return cwd_relative.string();
  }

  return mapping_relative.string();
}

std::string canonicalize_mapping_graph(const std::string& rml_string,
                                       const std::filesystem::path& base_dir) {
  const auto raw_lines = raw_non_empty_lines(rml_string);
  std::vector<std::string> subjects;
  subjects.reserve(raw_lines.size());
  for (const auto& line : raw_lines) {
    auto triple = split(line, "|||");
    if (triple.size() == 3) {
      subjects.push_back(triple[0]);
    }
  }

  std::vector<std::string> lines;
  lines.reserve(raw_lines.size());
  for (const auto& line : raw_lines) {
    auto triple = split(line, "|||");
    if (triple.size() != 3) {
      lines.push_back(line);
      continue;
    }

    triple[1] = canonicalize_mapping_term(triple[1]);
    triple[2] = canonicalize_mapping_term(triple[2]);
    const bool object_is_node = std::find(subjects.begin(), subjects.end(), triple[2]) != subjects.end();
    if (!object_is_node && is_source_path_predicate(triple[1]) && is_relative_source_path(triple[2])) {
      triple[2] = resolve_relative_source_path(base_dir, triple[2]);
    }
    lines.push_back(join(triple, "|||"));
  }
  std::map<std::string, std::string> source_names;
  for (const auto& line : lines) {
    auto triple = split(line, "|||");
    if (triple.size() == 3 && is_sd_name_predicate(triple[1])) {
      source_names[triple[0]] = triple[2];
    }
  }

  for (const auto& line : lines) {
    auto triple = split(line, "|||");
    if (triple.size() != 3 || triple[1] != "http://w3id.org/rml/source") {
      continue;
    }

    const auto source_name = source_names.find(triple[2]);
    if (source_name == source_names.end()) {
      continue;
    }

    bool has_path = false;
    for (const auto& path_line : lines) {
      auto path_triple = split(path_line, "|||");
      if (path_triple.size() == 3 && path_triple[0] == triple[2] &&
          path_triple[1] == "http://w3id.org/rml/path") {
        has_path = true;
        break;
      }
    }
    if (!has_path) {
      lines.push_back(triple[2] + "|||http://w3id.org/rml/path|||" + source_name->second);
    }
  }

  return join(lines, "\n");
}

// The values that the sources declare as missing with rml:null, by the path
// of the source. The empty value needs no entry, because every executor
// treats an empty field as a missing value.
NullValueMap get_null_values(const std::string& rml_string) {
  std::vector<std::vector<std::string>> triples;
  for (const auto& line : raw_non_empty_lines(rml_string)) {
    auto triple = split(line, "|||");
    if (triple.size() == 3) {
      triples.push_back(std::move(triple));
    }
  }

  NullValueMap null_values;
  for (const auto& null_triple : triples) {
    if (null_triple[1] != "http://w3id.org/rml/null" || null_triple[2].empty()) {
      continue;
    }
    // The source is named by its path, or by the node itself without a path.
    std::string path = null_triple[0];
    for (const auto& path_triple : triples) {
      if (path_triple[0] == null_triple[0] && path_triple[1] == "http://w3id.org/rml/path") {
        path = path_triple[2];
        break;
      }
    }
    auto& values = null_values[path];
    if (std::find(values.begin(), values.end(), null_triple[2]) == values.end()) {
      values.push_back(null_triple[2]);
    }
  }
  return null_values;
}

std::string new_bnode(const std::vector<std::string>& lines, const std::string& prefix = "b") {
  int max_id = 0;
  for (const auto& line : lines) {
    auto triple = split(line, "|||");
    if (triple.size() != 3) {
      continue;
    }
    for (const auto& node : {triple[0], triple[2]}) {
      if (node.rfind(prefix, 0) == 0) {
        const auto suffix = node.substr(prefix.size());
        if (!suffix.empty() && std::all_of(suffix.begin(), suffix.end(), ::isdigit)) {
          max_id = std::max(max_id, std::stoi(suffix));
        }
      }
    }
  }
  return prefix + std::to_string(max_id + 1);
}

void replace_blank_subjectmap_with_function(std::vector<std::string>& lines) {
  const std::string rml = "http://w3id.org/rml/";
  const std::string p_subject_map = rml + "subjectMap";
  const std::string p_term_type = rml + "termType";
  const std::string o_blank_node = rml + "BlankNode";
  const std::string p_function_execution = rml + "functionExecution";
  const std::string p_function = rml + "function";
  const std::string p_input = rml + "input";
  const std::string p_input_value_map = rml + "inputValueMap";
  const std::string p_constant = rml + "constant";
  const std::string fn_generate_unique_iri = "https://w3id.org/imec/idlab/function#generateUniqueIRI";

  std::vector<std::string> subject_maps;
  for (const auto& line : lines) {
    auto triple = split(line, "|||");
    if (triple.size() == 3 && triple[1] == p_subject_map) {
      subject_maps.push_back(triple[2]);
    }
  }

  for (const auto& subject_map : subject_maps) {
    auto outgoing = get_all_predicates_objects(lines, subject_map);
    if (outgoing.size() != 1 || outgoing[0] != std::make_pair(p_term_type, o_blank_node)) {
      continue;
    }
    if (!get_object(lines, subject_map, p_function_execution).empty()) {
      continue;
    }

    const auto function_node = new_bnode(lines);
    const auto input_node = new_bnode(lines);
    const auto input_value_map_node = new_bnode(lines);
    lines.push_back(subject_map + "|||" + p_function_execution + "|||" + function_node);
    lines.push_back(function_node + "|||" + p_function + "|||" + fn_generate_unique_iri);
    lines.push_back(function_node + "|||" + p_input + "|||" + input_node);
    lines.push_back(input_node + "|||" + p_input_value_map + "|||" + input_value_map_node);
    lines.push_back(input_value_map_node + "|||" + p_constant + "|||dt3fav");
  }
}

void handle_unique_iri_function_constants(std::vector<std::string>& lines) {
  const std::string function_predicate = "http://w3id.org/rml/function";
  const std::string function_object = "https://w3id.org/imec/idlab/function#generateUniqueIRI";
  const std::string input_predicate = "http://w3id.org/rml/input";
  const std::string input_value_map_predicate = "http://w3id.org/rml/inputValueMap";
  const std::string constant_predicate = "http://w3id.org/rml/constant";

  auto now = std::chrono::system_clock::now().time_since_epoch();
  auto timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
  int counter = 0;

  for (const auto& function_node : get_subject(lines, function_predicate, function_object)) {
    auto input_nodes = get_object(lines, function_node, input_predicate);
    if (input_nodes.empty()) {
      continue;
    }
    auto input_value_map_nodes = get_object(lines, input_nodes[0], input_value_map_predicate);
    if (input_value_map_nodes.empty()) {
      continue;
    }
    auto constants = get_object(lines, input_value_map_nodes[0], constant_predicate);
    if (constants.empty()) {
      continue;
    }
    auto uri = constants[0];
    if (!uri.empty() && uri.back() != '/') {
      uri += "/";
    }
    set_object(lines, input_value_map_nodes[0], constant_predicate,
               uri + std::to_string(timestamp_ms) + std::to_string(counter++));
  }
}

std::string patch_mapping_graph(const std::string& rml_string) {
  auto lines = raw_non_empty_lines(rml_string);
  replace_blank_subjectmap_with_function(lines);
  handle_unique_iri_function_constants(lines);
  return join(lines, "\n");
}

std::vector<std::string> normalize_mapping(const std::string& rml_string) {
  auto normalized = normalize_rml_mapping_string(rml_string, kBlankNodeSeed);

  std::vector<std::string> graphs;
  for (const auto& graph : split(normalized, "====")) {
    auto cleaned = trim(graph);
    if (!cleaned.empty()) {
      graphs.push_back(cleaned);
    }
  }
  std::sort(graphs.begin(), graphs.end());
  return graphs;
}

std::vector<std::string> handle_functions(const std::vector<std::string>& graphs) {
  const auto input = join(graphs, "===");
  auto resolved = resolve_rml_functions_string(input);
  if (trim(resolved).empty()) {
    throw std::runtime_error("Function resolution failed.");
  }
  return split(trim(resolved), "===");
}

IteratorMap get_iterators_for_graph(const std::string& graph) {
  IteratorMap iterators;
  auto lines = non_empty_lines(graph);
  for (const auto& line : lines) {
    auto source_ref = split(line, "|||");
    if (source_ref.size() != 3 || source_ref[1] != "http://w3id.org/rml/source") {
      continue;
    }
    const auto logical_source_node = source_ref[0];
    const auto source_node = source_ref[2];
    std::string iterator;
    std::string path;
    std::string reference_formulation;

    for (const auto& source_line : lines) {
      auto source_triple = split(source_line, "|||");
      if (source_triple.size() != 3 || source_triple[0] != logical_source_node) {
        continue;
      }
      if (source_triple[1] == "http://w3id.org/rml/referenceFormulation") {
        reference_formulation = source_triple[2];
      } else if (source_triple[1] == "http://w3id.org/rml/iterator") {
        iterator = source_triple[2];
      }
    }

    for (const auto& path_line : lines) {
      auto path_triple = split(path_line, "|||");
      if (path_triple.size() == 3 && path_triple[0] == source_node &&
          path_triple[1] == "http://w3id.org/rml/path") {
        path = path_triple[2];
        break;
      }
    }
    if (path.empty()) {
      path = source_node;
    }

    if (!path.empty()) {
      iterators[path] = {
          {"iterator", iterator},
          {"reference_formulation", reference_formulation},
      };
    }
  }
  return iterators;
}

std::vector<IteratorMap> get_iterators(const std::vector<std::string>& graphs) {
  std::vector<IteratorMap> iterators;
  for (const auto& graph : graphs) {
    iterators.push_back(get_iterators_for_graph(graph));
  }
  return iterators;
}

std::vector<std::string> get_base_uris(const std::vector<std::string>& graphs,
                                       const std::string& default_base_uri) {
  std::vector<std::string> base_uris;
  for (const auto& graph : graphs) {
    std::string triples_map;
    std::string graph_base_uri = default_base_uri;
    auto lines = non_empty_lines(graph);
    for (const auto& line : lines) {
      auto triple = split(line, "|||");
      if (triple.size() == 3 && triple[1] == "http://www.w3.org/1999/02/22-rdf-syntax-ns#type" &&
          triple[2] == "http://w3id.org/rml/TriplesMap") {
        triples_map = triple[0];
        break;
      }
    }
    if (!triples_map.empty()) {
      for (const auto& line : lines) {
        auto triple = split(line, "|||");
        if (triple.size() == 3 && triple[0] == triples_map &&
            triple[1] == "http://w3id.org/rml/baseIRI") {
          graph_base_uri = triple[2];
          break;
        }
      }
    }
    base_uris.push_back(graph_base_uri);
  }
  return base_uris;
}

std::string normalize_jsonpath_references(std::string ra_string) {
  ra_string = std::regex_replace(ra_string, std::regex(R"(\$\['([^']+)'\])"), "$1");
  std::size_t pos = 0;
  while ((pos = ra_string.find("$.", pos)) != std::string::npos) {
    ra_string.replace(pos, 2, "");
  }
  return ra_string;
}

std::string python_quote(const std::string& value) {
  std::string escaped = "'";
  for (char ch : value) {
    if (ch == '\\' || ch == '\'') {
      escaped += '\\';
    }
    escaped += ch;
  }
  escaped += "'";
  return escaped;
}

std::string iterators_repr(const std::vector<IteratorMap>& iterators) {
  std::vector<std::string> graph_entries;
  for (const auto& graph_iterators : iterators) {
    std::vector<std::string> source_entries;
    for (const auto& [source, config] : graph_iterators) {
      std::vector<std::string> config_entries;
      for (const auto& [key, value] : config) {
        config_entries.push_back(python_quote(key) + ": " + python_quote(value));
      }
      source_entries.push_back(python_quote(source) + ": {" + join(config_entries, ", ") + "}");
    }
    graph_entries.push_back("{" + join(source_entries, ", ") + "}");
  }
  return "[" + join(graph_entries, ", ") + "]";
}

std::string list_repr(const std::vector<std::string>& values) {
  std::vector<std::string> quoted;
  for (const auto& value : values) {
    quoted.push_back(python_quote(value));
  }
  return "[" + join(quoted, ", ") + "]";
}

RuntimePlan build_runtime_plan(const Options& options) {
  const auto raw_mapping = read_mapping_source(options);
  const auto base_dir = mapping_base_dir(options);
  std::string parsed_mapping = parse_rdf_string(raw_mapping);
  if (parsed_mapping.rfind("Error:", 0) == 0) {
    throw std::runtime_error("RML parsing failed: " + parsed_mapping);
  }

  // the natural datatypes of RML-Core are not those of a mapping in the legacy
  // vocabulary (RML 1.0, R2RML), whose references give simple literals
  const bool natural_datatypes = !uses_legacy_vocabulary(parsed_mapping);
  auto compatible_mapping = canonicalize_mapping_graph(parsed_mapping, base_dir);
  auto patched_mapping = patch_mapping_graph(compatible_mapping);
  auto normalized_graphs = normalize_mapping(patched_mapping);
  normalized_graphs = handle_functions(normalized_graphs);

  auto graph_iterators = get_iterators(normalized_graphs);
  auto graph_base_uris = get_base_uris(normalized_graphs, options.base_uri);
  std::vector<std::string> ra_expressions;
  std::vector<IteratorMap> ra_iterators;
  std::vector<std::string> ra_base_uris;
  for (std::size_t i = 0; i < normalized_graphs.size(); ++i) {
    const auto converted = create_relational_algebra_string(normalized_graphs[i], natural_datatypes);
    for (const auto& line : non_empty_lines(converted)) {
      ra_expressions.push_back(line);
      ra_iterators.push_back(graph_iterators[i]);
      ra_base_uris.push_back(graph_base_uris[i]);
    }
  }

  return {
      normalize_jsonpath_references(join(ra_expressions, "\n") + "\n"),
      ra_iterators,
      ra_base_uris,
      get_null_values(compatible_mapping),
  };
}

std::vector<std::vector<std::string>> get_ra_sources(const std::string& ra) {
  auto result = get_ra_sources_string(ra);

  std::vector<std::vector<std::string>> sources;
  for (const auto& line : non_empty_lines(result)) {
    sources.push_back(split(line, "|||"));
  }
  return sources;
}

bool has_json_extension(const std::string& source) {
  auto extension = std::filesystem::path(source).extension().string();
  std::transform(extension.begin(), extension.end(), extension.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return extension == ".json";
}

bool is_csv_reference_formulation(const std::string& value) {
  return value.empty() ||
         value == "http://w3id.org/rml/CSV" ||
         value == "http://semweb.mmlab.be/ns/ql#CSV";
}

RuntimeSourceMap preprocess_runtime_inputs(const RuntimePlan& plan,
                                           const RuntimeSourceMap& provided_sources) {
  auto sources = get_ra_sources(plan.ra);
  RuntimeSourceMap in_memory_data;
  std::vector<std::string> loaded_sources;

  for (std::size_t i = 0; i < sources.size(); ++i) {
    const IteratorMap empty_iterators;
    const auto& iterators = i < plan.iterators.size() ? plan.iterators[i] : empty_iterators;

    for (const auto& source : sources[i]) {
      if (std::find(loaded_sources.begin(), loaded_sources.end(), source) != loaded_sources.end()) {
        continue;
      }

      const auto iterator = iterators.find(source);
      const auto provided_source = provided_sources.find(source);
      if (iterator == iterators.end()) {
        if (provided_source != provided_sources.end()) {
          in_memory_data[source] = encode_csv_source_config(provided_source->second);
          loaded_sources.push_back(source);
          continue;
        }
        if (has_json_extension(source)) {
          in_memory_data[source] = encode_json_source_config("$[*]");
          loaded_sources.push_back(source);
        }
        continue;
      }

      const auto reference_formulation = iterator->second.find("reference_formulation");
      const auto iterator_value = iterator->second.find("iterator");
      const std::string iterator_text = iterator_value == iterator->second.end() ? "" : iterator_value->second;
      const std::string reference_text = reference_formulation == iterator->second.end()
                                             ? ""
                                             : reference_formulation->second;
      if (provided_source != provided_sources.end()) {
        if (reference_text == "http://w3id.org/rml/XPath") {
          if (iterator_text.empty()) {
            throw std::runtime_error("Missing iterator for in-memory XML source: " + source);
          }
          in_memory_data[source] = encode_xml_source_data(iterator_text, provided_source->second);
        } else if (reference_text == "http://w3id.org/rml/JSONPath") {
          if (iterator_text.empty()) {
            throw std::runtime_error("Missing iterator for in-memory JSON source: " + source);
          }
          if (JsonSourceReader::supports_iterator(iterator_text)) {
            in_memory_data[source] = encode_json_source_data(iterator_text, provided_source->second);
          } else {
            in_memory_data[source] = encode_csv_source_config(
                preprocess_json_to_csv(source, iterator_text, provided_source->second));
          }
        } else if (is_csv_reference_formulation(reference_text)) {
          in_memory_data[source] = encode_csv_source_config(provided_source->second);
        } else {
          throw std::runtime_error("Unsupported reference formulation for in-memory source '" + source +
                                   "': " + reference_text);
        }
        loaded_sources.push_back(source);
        continue;
      }

      if (iterator_value == iterator->second.end()) {
        throw std::runtime_error("Missing iterator for source: " + source);
      }
      if (is_csv_reference_formulation(reference_text)) {
        loaded_sources.push_back(source);
        continue;
      }
      if (reference_formulation != iterator->second.end() &&
          reference_formulation->second == "http://w3id.org/rml/XPath") {
        in_memory_data[source] = encode_xml_source_config(iterator_value->second);
        loaded_sources.push_back(source);
        continue;
      }
      if (reference_formulation != iterator->second.end() &&
          reference_formulation->second != "http://w3id.org/rml/JSONPath") {
        throw std::runtime_error("Unsupported reference formulation for source '" + source +
                                 "': " + reference_formulation->second);
      }

      if (JsonSourceReader::supports_iterator(iterator_value->second)) {
        in_memory_data[source] = encode_json_source_config(iterator_value->second);
      } else {
        in_memory_data[source] = encode_csv_source_config(preprocess_json_to_csv(source, iterator_value->second));
      }
      loaded_sources.push_back(source);
    }
  }
  return in_memory_data;
}

}  // namespace

std::string generate_plan(const Options& options) {
  auto plan = build_runtime_plan(options);
  return plan.ra + "<==>" + iterators_repr(plan.iterators) + "<==>" + list_repr(plan.base_uris);
}

std::string execute_mapping(const Options& options) {
  auto plan = build_runtime_plan(options);
  source_null_values = plan.null_values;
  auto in_memory_data = preprocess_runtime_inputs(plan, options.in_memory_sources);
  const bool keep_in_memory = options.output_file_path.empty();
  const auto plan_partitions = create_plan_partitions(
      plan.ra,
      join(plan.base_uris, "\n"),
      options.base_uri,
      options.output_file_path,
      kContinueOnError,
      options.materialize_constants == "true",
      options.heuristic_ordering == "true",
      in_memory_data.empty());

  const auto execution_result = execute_physical_plan_partitions(
      plan_partitions,
      options.threading_enabled,
      options.output_file_path,
      keep_in_memory,
      in_memory_data);
  const auto sep = execution_result.find("|||");
  if (sep == std::string::npos) {
    throw std::runtime_error("Executor returned malformed result.");
  }
  return keep_in_memory ? trim(execution_result.substr(sep + 3)) : "";
}
