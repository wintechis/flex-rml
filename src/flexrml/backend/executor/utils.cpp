#include "utils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////

std::vector<std::string> split_by_substring(const std::string& str, const std::string& delimiter) {
  std::vector<std::string> result;
  size_t start = 0;
  size_t end = str.find(delimiter);

  while (end != std::string::npos) {
    result.push_back(str.substr(start, end - start));
    start = end + delimiter.length();
    end = str.find(delimiter, start);
  }

  result.push_back(str.substr(start));

  return result;
}

void split_csv_line_into(const std::string& str, char separator, std::vector<std::string>& result) {
  if (result.capacity() < 64) {
    result.reserve(64);
  }

  std::size_t column = 0;
  if (result.empty()) {
    result.emplace_back();
  } else {
    result[0].clear();
  }

  auto next_token = [&result, &column]() -> std::string& {
    ++column;
    if (column == result.size()) {
      result.emplace_back();
    } else {
      result[column].clear();
    }
    return result[column];
  };

  std::string* token = &result[0];
  bool insideQuotes = false;

  for (std::size_t i = 0; i < str.size(); ++i) {
    const char c = str[i];
    if (c == '"') {
      // Inside a quoted field, two quotation marks stand for one.
      if (insideQuotes && i + 1 < str.size() && str[i + 1] == '"') {
        token->push_back('"');
        ++i;
      } else {
        insideQuotes = !insideQuotes;
      }
    } else if (c == separator && !insideQuotes) {
      token = &next_token();
    } else {
      // Only append non-control characters.
      if (!iscntrl(static_cast<unsigned char>(c))) {
        token->push_back(c);
      }
    }
  }

  if (insideQuotes) {
    std::cout << "Runtime error occurred. Malformed CSV: unmatched quote." << std::endl;
    std::exit(1);
  }
  result.resize(column + 1);
}

bool split_csv_line_views_into(const std::string& str, char separator, std::vector<std::string_view>& result) {
  if (result.capacity() < 64) {
    result.reserve(64);
  }

  result.clear();

  const char* data = str.data();
  const std::size_t size = str.size();
  if (std::memchr(data, '"', size) != nullptr ||
      std::memchr(data, '\r', size) != nullptr ||
      std::memchr(data, '\n', size) != nullptr ||
      (separator != '\t' && std::memchr(data, '\t', size) != nullptr)) {
    return false;
  }

  const char* const end = data + size;
  const char* field_start = data;
  const char* cursor = data;

  while (cursor < end) {
    const auto remaining = static_cast<std::size_t>(end - cursor);
    const void* match = std::memchr(cursor, separator, remaining);
    if (match == nullptr) {
      break;
    }

    const char* separator_pos = static_cast<const char*>(match);
    result.emplace_back(field_start, static_cast<std::size_t>(separator_pos - field_start));
    cursor = separator_pos + 1;
    field_start = cursor;
  }

  result.emplace_back(field_start, static_cast<std::size_t>(end - field_start));
  return true;
}

std::vector<std::string> split_csv_line(const std::string& str, char separator) {
  std::vector<std::string> result;
  split_csv_line_into(str, separator, result);
  return result;
}

bool is_default_graph_marker(const std::string& graph) {
  return graph == "http://w3id.org/rml/defaultGraph" || graph == "<http://w3id.org/rml/defaultGraph>";
}

std::string format_statement(const std::string& subject, const std::string& predicate, const std::string& object) {
  std::string result;
  format_statement_into(subject, predicate, object, result);
  return result;
}

std::string format_statement(const std::string& subject, const std::string& predicate, const std::string& object, const std::string& graph) {
  std::string result;
  format_statement_into(subject, predicate, object, graph, result);
  return result;
}

void format_statement_into(const std::string& subject, const std::string& predicate, const std::string& object, std::string& out) {
  out.clear();
  const std::size_t required_size = subject.size() + predicate.size() + object.size() + 6;
  if (out.capacity() < required_size) {
    out.reserve(required_size);
  }
  out.append(subject);
  out.push_back(' ');
  out.append(predicate);
  out.push_back(' ');
  out.append(object);
  out.append(" .\n");
}

void format_statement_into(const std::string& subject, const std::string& predicate, const std::string& object, const std::string& graph, std::string& out) {
  if (graph.empty() || is_default_graph_marker(graph)) {
    format_statement_into(subject, predicate, object, out);
    return;
  }

  out.clear();
  const std::size_t required_size = subject.size() + predicate.size() + object.size() + graph.size() + 7;
  if (out.capacity() < required_size) {
    out.reserve(required_size);
  }
  out.append(subject);
  out.push_back(' ');
  out.append(predicate);
  out.push_back(' ');
  out.append(object);
  out.push_back(' ');
  out.append(graph);
  out.append(" .\n");
}

int get_index(const std::vector<std::string>& input_vector, std::string searched_element) {
  auto it = std::find(input_vector.begin(), input_vector.end(), searched_element);

  if (it != input_vector.end()) {
    int index = std::distance(input_vector.begin(), it);
    return index;
  } else {
    std::cout << "Element '" << searched_element << "' not found in input data!" << std::endl;
    std::exit(1);
  }
}

uint64_t combinedHash(std::vector<std::string>& fields) {
  uint64_t hash = 0;
  for (const auto& field : fields) {
    uint64_t fieldHash = XXH3_64bits(field.data(), field.size());
    hash ^= fieldHash + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
  }
  return hash;
}

std::string replace_substring(const std::string& original, const std::string& toReplace, const std::string& replacement) {
  std::string result = original;
  std::size_t pos = result.find(toReplace);
  if (pos != std::string::npos) {
    result.replace(pos, toReplace.length(), replacement);
  }
  return result;
}

std::string clean_blank_node(std::string_view raw) {
  // sequence number
  static std::atomic_uint64_t seq{0};

  std::string out;
  out.reserve(raw.size());

  // keep letters, digits, '_', '.', '-'  (no ':' or '/')
  for (unsigned char c : raw) {
    if (std::isalnum(c) || c == '_' || c == '.' || c == '-')
      out.push_back(static_cast<char>(c));
  }

  // trim leading '.' or '-' …
  while (!out.empty() && (out.front() == '.' || out.front() == '-'))
    out.erase(out.begin());
  // … and trailing '.'
  while (!out.empty() && out.back() == '.')
    out.pop_back();

  // fallback if nothing valid remains
  if (out.empty()) {
    uint64_t id = seq.fetch_add(1, std::memory_order_relaxed);
    out = "bnode" + std::to_string(id);
  }
  return out;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////// RML Functions
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////
std::unordered_map<std::string, std::string> uri_map;

std::vector<std::string> extract_substrings(const std::string& str);
void expand_template_term_into(const std::string& term_map,
                               const std::string& term_type,
                               std::unordered_map<std::string, std::string>& map,
                               std::string& result);

static std::string transform_string(const std::string& input) {
  static constexpr std::string_view digit_map[10] = {
      "A01f", "B08f", "C997", "D745", "EEAF",
      "FFNb", "GGbf", "HHQf", "IIDv", "JJ9W"};

  std::string result;
  result.reserve(input.size() * 2);

  for (unsigned char ch : input) {
    if (ch >= 'a' && ch <= 'z') {
      result += static_cast<char>((ch - 'a' + 1) % 26 + 'a');
    } else if (ch >= 'A' && ch <= 'Z') {
      result += static_cast<char>((ch - 'A' + 1) % 26 + 'A');
    } else if (ch >= '0' && ch <= '9') {
      result += digit_map[ch - '0'];
    } else {
      result += '_';
    }
  }

  return result;
}

std::string get_local_now_iso8601() {
  using namespace std::chrono;
  using centiseconds = duration<long long, std::centi>;
  auto now = floor<centiseconds>(system_clock::now());
  zoned_time<centiseconds> zt{current_zone(), now};

  return std::format("{:%FT%T%Ez}", zt);
}

std::string get_current_date_time_string() {
  using namespace std::chrono;

  const auto now = system_clock::now();
  const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;

  const std::time_t tt = system_clock::to_time_t(now);
  std::tm tm{};

#ifdef _WIN32
  localtime_s(&tm, &tt);
#else
  localtime_r(&tt, &tm);
#endif

  std::ostringstream oss;
  oss << std::put_time(&tm, "%Y%m%d%H%M%S")
      << std::setw(3) << std::setfill('0') << ms.count();

  return oss.str();
}

std::string generate_random_string(std::size_t length) {
  static const std::string chars =
      "0123456789"
      "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
      "abcdefghijklmnopqrstuvwxyz";

  static std::random_device rd;
  static std::mt19937 gen(rd());
  static std::uniform_int_distribution<> dist(0, chars.size() - 1);

  std::string result;
  result.reserve(length);

  for (std::size_t i = 0; i < length; ++i) {
    result += chars[dist(gen)];
  }

  return result;
}

std::string resolve_function_input(const std::vector<std::string>& commands,
                                   std::size_t input_index,
                                   std::unordered_map<std::string, std::string>& row) {
  const std::size_t offset = 1 + input_index * 3;
  if (offset + 2 >= commands.size()) {
    return "";
  }

  const std::string& input_kind = commands[offset + 1];
  const std::string& input_value = commands[offset + 2];

  if (input_kind == "constant") {
    return input_value;
  }

  if (input_kind == "reference") {
    auto it = row.find(input_value);
    if (it == row.end()) {
      std::cout << "Error: Function input reference not found: '" << input_value << "'" << std::endl;
      exit(1);
    }
    return it->second;
  }

  if (input_kind == "template") {
    std::string resolved = input_value;
    std::vector<std::string> matches = extract_substrings(resolved);
    for (const auto& match : matches) {
      auto it = row.find(match);
      if (it == row.end()) {
        std::cout << "Error: Function input template reference not found: '" << match << "'" << std::endl;
        exit(1);
      }
      resolved = replace_substring(resolved, "{" + match + "}", it->second);
    }
    return resolved;
  }

  if (input_kind == "function") {
    std::string nested_function = input_value;
    size_t pos = 0;
    while ((pos = nested_function.find("%3B%3B", pos)) != std::string::npos) {
      nested_function.replace(pos, 6, ";;");
      pos += 2;
    }
    return handle_function_call(nested_function, 0, "", row);
  }

  std::cout << "Error: Unsupported function input kind: '" << input_kind << "'" << std::endl;
  exit(1);
}

std::string handle_function_call(std::string function_signature,
                                 int line_count,
                                 std::string realation_name,
                                 std::unordered_map<std::string, std::string>& row) {
  // 1. Split command
  const std::vector<std::string> commands = split_by_substring(function_signature, ";;");
  const std::string function_type = commands[0];

  if (function_type == "==FUNC==DATE_NOW") {
    // Handle date time function call.
    const std::string time = get_local_now_iso8601();
    return time;
  } else if (function_type == "==FUNC==RANDOM") {
    constexpr const std::size_t length = 40;
    std::string random_string = generate_random_string(length);
    return random_string;
  } else if (function_type == "==FUNC==ALWAYS_RETURNS_ABC") {
    return "ABC";
  } else if (function_type == "==FUNC==EQUAL") {
    return resolve_function_input(commands, 0, row) == resolve_function_input(commands, 1, row) ? "true" : "false";
  } else if (function_type == "==FUNC==ADD") {
    const double left = std::stod(resolve_function_input(commands, 0, row));
    const double right = std::stod(resolve_function_input(commands, 1, row));
    std::ostringstream out;
    out << std::defaultfloat << (left + right);
    return out.str();
  } else if (function_type == "==FUNC==MULTIPLY") {
    const double left = std::stod(resolve_function_input(commands, 0, row));
    const double right = std::stod(resolve_function_input(commands, 1, row));
    std::ostringstream out;
    out << std::defaultfloat << (left * right);
    return out.str();
  } else if (function_type == "==FUNC==DIVIDE") {
    const double left = std::stod(resolve_function_input(commands, 0, row));
    const double right = std::stod(resolve_function_input(commands, 1, row));
    std::ostringstream out;
    out << std::defaultfloat << (left / right);
    return out.str();
  } else if (function_type == "==FUNC==TO_BOOL") {
    const std::string value = resolve_function_input(commands, 0, row);
    return value == "1" ? "true" : "false";
  } else if (function_type == "==FUNC==TO_UPPER_CASE") {
    std::string value = resolve_function_input(commands, 0, row);
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
      return static_cast<char>(std::toupper(c));
    });
    return value;
  } else if (function_type == "==FUNC==TO_UPPER_CASE_URL") {
    std::string value = resolve_function_input(commands, 0, row);
    const bool has_scheme = value.starts_with("http://") || value.starts_with("https://") ||
                            value.starts_with("HTTP://") || value.starts_with("HTTPS://");
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
      return static_cast<char>(std::toupper(c));
    });
    if (!has_scheme) {
      value = "http://" + value;
    }
    return value;
  } else if (function_type == "==FUNC==STRING_LENGTH") {
    const std::string value = resolve_function_input(commands, 0, row);
    return std::to_string(value.size());
  } else if (function_type == "==FUNC==STRING_SUBSTRING") {
    const std::string value = resolve_function_input(commands, 0, row);
    const std::string start_value = resolve_function_input(commands, 1, row);
    std::size_t start = 0;
    try {
      start = static_cast<std::size_t>(std::stoll(start_value));
    } catch (const std::exception&) {
      std::cout << "Error: Invalid substring start index: '" << start_value << "'" << std::endl;
      exit(1);
    }
    if (start > value.size()) {
      return "NULL";
    }
    if (start == value.size()) {
      return "";
    }
    return value.substr(start);
  } else if (function_type == "==FUNC==STRING_REPLACE") {
    std::string value = resolve_function_input(commands, 0, row);
    const std::string find_value = resolve_function_input(commands, 1, row);
    const std::string replace_value = resolve_function_input(commands, 2, row);
    if (find_value.empty()) {
      return value;
    }
    size_t pos = 0;
    while ((pos = value.find(find_value, pos)) != std::string::npos) {
      value.replace(pos, find_value.length(), replace_value);
      pos += replace_value.length();
    }
    return value;
  } else if (function_type == "==FUNC==ESCAPE") {
    const std::string value = resolve_function_input(commands, 0, row);
    const std::string mode = resolve_function_input(commands, 1, row);
    if (mode != "html") {
      std::cout << "Error: Unsupported escape mode: '" << mode << "'" << std::endl;
      exit(1);
    }

    std::string escaped;
    escaped.reserve(value.size());
    for (const char c : value) {
      if (c == '&') {
        escaped += "&amp;";
      } else if (c == '<') {
        escaped += "&lt;";
      } else if (c == '>') {
        escaped += "&gt;";
      } else if (c == '"') {
        escaped += "&quot;";
      } else if (c == '\'') {
        escaped += "&#39;";
      } else {
        escaped.push_back(c);
      }
    }
    return escaped;
  } else if (function_type == "==FUNC==GENERATE_IRI") {
    // Assume only one input
    const std::string base_iri = resolve_function_input(commands, 0, row);

    std::string to_add = transform_string(std::to_string(line_count) + realation_name);

    const std::string generated_uri = base_iri + to_add;

    return generated_uri;
  } else {
    // No funciton found
    std::cout << "Error: Requested function not found. Got: '" << function_signature << "'" << std::endl;
    exit(1);
  }
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////// CREATE Function //////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
std::vector<std::string> extract_substrings(const std::string& str) {
  std::vector<std::string> substrings;
  substrings.reserve(5);

  size_t startPos = 0;

  while ((startPos = str.find('{', startPos)) != std::string::npos) {
    if (startPos > 0 && str[startPos - 1] == '\\') {
      startPos++;
      continue;
    }

    size_t endPos = startPos + 1;
    while (endPos < str.size()) {
      if (str[endPos] == '}' && !(endPos > 0 && str[endPos - 1] == '\\')) {
        std::string extracted = str.substr(startPos + 1, endPos - startPos - 1);
        std::string unescaped;
        unescaped.reserve(extracted.size());
        for (size_t i = 0; i < extracted.size(); ++i) {
          if (extracted[i] == '\\' && i + 1 < extracted.size() &&
              (extracted[i + 1] == '{' || extracted[i + 1] == '}')) {
            continue;
          }
          unescaped.push_back(extracted[i]);
        }
        substrings.emplace_back(std::move(unescaped));
        startPos = endPos + 1;
        break;
      }
      endPos++;
    }

    if (endPos >= str.size()) {
      break;
    }
  }
  return substrings;
}

void append_safe_iri(std::string_view node, bool encode_non_ascii, std::string& out) {
  static constexpr std::array<bool, 128> needs_encoding_map = [] {
    std::array<bool, 128> map{};
    map[' '] = true;
    map['!'] = true;
    map['"'] = true;
    map['#'] = true;
    map['$'] = true;
    map['%'] = true;
    map['&'] = true;
    map['\''] = true;
    map['('] = true;
    map[')'] = true;
    map['*'] = true;
    map['+'] = true;
    map[','] = true;
    map['/'] = true;
    map[':'] = true;
    map[';'] = true;
    map['<'] = true;
    map['='] = true;
    map['>'] = true;
    map['?'] = true;
    map['@'] = true;
    map['['] = true;
    map['\\'] = true;
    map[']'] = true;
    map['{'] = true;
    map['|'] = true;
    map['}'] = true;
    return map;
  }();

  static constexpr std::array<std::string_view, 128> encode_map = [] {
    std::array<std::string_view, 128> map{};
    map[' '] = "%20";
    map['!'] = "%21";
    map['"'] = "%22";
    map['#'] = "%23";
    map['$'] = "%24";
    map['%'] = "%25";
    map['&'] = "%26";
    map['\''] = "%27";
    map['('] = "%28";
    map[')'] = "%29";
    map['*'] = "%2A";
    map['+'] = "%2B";
    map[','] = "%2C";
    map['/'] = "%2F";
    map[':'] = "%3A";
    map[';'] = "%3B";
    map['<'] = "%3C";
    map['='] = "%3D";
    map['>'] = "%3E";
    map['?'] = "%3F";
    map['@'] = "%40";
    map['['] = "%5B";
    map['\\'] = "%5C";
    map[']'] = "%5D";
    map['{'] = "%7B";
    map['|'] = "%7C";
    map['}'] = "%7D";
    return map;
  }();

  static constexpr char hex_digits[] = "0123456789ABCDEF";
  bool needs_encoding = false;
  std::size_t encoded_size = node.size();

  for (unsigned char c : node) {
    if (c < needs_encoding_map.size() && needs_encoding_map[c]) {
      needs_encoding = true;
      encoded_size += encode_map[c].size() - 1;
    } else if (encode_non_ascii && c > 127) {
      needs_encoding = true;
      encoded_size += 2;
    }
  }

  if (!needs_encoding) {
    out.append(node);
    return;
  }

  const std::size_t required_size = out.size() + encoded_size;
  if (out.capacity() < required_size) {
    out.reserve(required_size);
  }

  for (unsigned char c : node) {
    if (c < encode_map.size() && !encode_map[c].empty()) {
      out.append(encode_map[c]);
    } else if (encode_non_ascii && c > 127) {
      out.push_back('%');
      out.push_back(hex_digits[(c >> 4) & 0x0F]);
      out.push_back(hex_digits[c & 0x0F]);
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
}

std::string make_safe_iri(std::string_view node, bool encode_non_ascii) {
  std::string result;
  append_safe_iri(node, encode_non_ascii, result);
  return result;
}

bool has_invalid_iri_char(std::string_view value) {
  for (const char c : value) {
    switch (c) {
      case ' ':
      case '!':
      case '"':
      case '\'':
      case '(':
      case ')':
      case ',':
      case '[':
      case ']':
        return true;
      default:
        break;
    }
  }
  return false;
}

std::string handle_term_type(const std::string& term_type,
                             std::string_view rdf_term,
                             const std::string& lang_tag,
                             const std::string& data_type) {
  if (term_type == "uri" || term_type == "iri" || term_type == "unsafeiri") {
    // Check for invalid characters
    if ((term_type == "uri" || term_type == "iri") && has_invalid_iri_char(rdf_term)) {
      std::string error_msg;
      error_msg.reserve(rdf_term.size() + 58);
      error_msg.append("Error: invalid IRI detected for node: '");
      error_msg.append(rdf_term);
      error_msg.append("'. ");
      if (continue_on_error == true) {
        std::cout << error_msg << "Skipping!\n";
      }
      error_msg += "Stop!";
      throw std::runtime_error(error_msg);
    }
    std::string result;
    result.reserve(rdf_term.size() + 2);
    result.push_back('<');
    result.append(rdf_term);
    result.push_back('>');
    return result;
  } else if (term_type == "blanknode") {
    std::string rdf_term_clean = clean_blank_node(rdf_term);
    std::string result;
    result.reserve(rdf_term_clean.size() + 2);
    result.append("_:");
    result.append(rdf_term_clean);
    return result;

  } else if (term_type == "literal") {
    std::string literal;
    literal.reserve(rdf_term.size() + data_type.size() + lang_tag.size() + 6);
    literal.push_back('"');
    append_literal_lexical_form(rdf_term, literal);
    literal.push_back('"');

    // datatype is more important then langtag
    if (data_type != "None") {
      literal.append("^^<");
      literal.append(data_type);
      literal.push_back('>');
    } else if (lang_tag != "None") {
      literal.push_back('@');
      literal.append(lang_tag);
    }
    return literal;
  }
  // Return an empty string for unsupported term types
  std::string error_msg =
      "Error: unsupported term type. Valid term types are 'uri', 'iri', "
      "'unsafeiri', 'blanknode', 'literal'. Received: " +
      term_type;
  std::cout << error_msg << std::endl;
  throw std::runtime_error(error_msg);
}

void handle_term_type_into(const std::string& term_type,
                           std::string_view rdf_term,
                           const std::string& lang_tag,
                           std::string_view data_type,
                           std::string& out) {
  out.clear();
  if (term_type == "uri" || term_type == "iri" || term_type == "unsafeiri") {
    if ((term_type == "uri" || term_type == "iri") && has_invalid_iri_char(rdf_term)) {
      std::string error_msg;
      error_msg.reserve(rdf_term.size() + 58);
      error_msg.append("Error: invalid IRI detected for node: '");
      error_msg.append(rdf_term);
      error_msg.append("'. ");
      if (continue_on_error == true) {
        std::cout << error_msg << "Skipping!\n";
      }
      error_msg += "Stop!";
      throw std::runtime_error(error_msg);
    }
    const std::size_t required_size = rdf_term.size() + 2;
    if (out.capacity() < required_size) {
      out.reserve(required_size);
    }
    out.push_back('<');
    out.append(rdf_term);
    out.push_back('>');
    return;
  }

  if (term_type == "blanknode") {
    std::string rdf_term_clean = clean_blank_node(rdf_term);
    const std::size_t required_size = rdf_term_clean.size() + 2;
    if (out.capacity() < required_size) {
      out.reserve(required_size);
    }
    out.append("_:");
    out.append(rdf_term_clean);
    return;
  }

  if (term_type == "literal") {
    const std::size_t required_size = rdf_term.size() + data_type.size() + lang_tag.size() + 6;
    if (out.capacity() < required_size) {
      out.reserve(required_size);
    }
    out.push_back('"');
    append_literal_lexical_form(rdf_term, out);
    out.push_back('"');

    if (data_type != "None") {
      out.append("^^<");
      out.append(data_type);
      out.push_back('>');
    } else if (lang_tag != "None") {
      out.push_back('@');
      out.append(lang_tag);
    }
    return;
  }

  std::string error_msg =
      "Error: unsupported term type. Valid term types are 'uri', 'iri', "
      "'unsafeiri', 'blanknode', 'literal'. Received: " +
      term_type;
  std::cout << error_msg << std::endl;
  throw std::runtime_error(error_msg);
}

std::string unmaskString(std::string_view input) {
  if (input.find('\\') == std::string_view::npos) {
    return std::string(input);
  }

  std::string output;
  output.reserve(input.size());

  for (size_t i = 0; i < input.size(); ++i) {
    if (input[i] == '\\' && (i + 1 < input.size()) &&
        (input[i + 1] == '{' || input[i + 1] == '}')) {
      // Skip the backslash and add the next character
      output.push_back(input[i + 1]);
      ++i;  // Skip the next character since it is already added
    } else {
      // Add the current character to the output
      output.push_back(input[i]);
    }
  }

  return output;
}

std::string resolve_annotation_value(const std::string& annotation,
                                     std::unordered_map<std::string, std::string>& map) {
  if (annotation == "None") {
    return annotation;
  }

  if (annotation.starts_with("==FUNC==")) {
    return handle_function_call(annotation, 0, "", map);
  }

  std::string resolved = annotation;
  if (resolved.find('{') != std::string::npos) {
    std::vector<std::string> matches = extract_substrings(resolved);
    if (!matches.empty()) {
      for (const auto& match : matches) {
        auto it = map.find(match);
        resolved = replace_substring(resolved, "{" + match + "}", it != map.end() ? it->second : std::string{});
      }
      return unmaskString(resolved);
    }
  }

  auto it = map.find(annotation);
  if (it != map.end()) {
    return it->second;
  }

  return annotation;
}

std::string escape_braces(const std::string& value) {
  std::string escaped;
  escaped.reserve(value.size() * 2);

  for (char c : value) {
    if (c == '{' || c == '}') {
      escaped.push_back('\\');
    }
    escaped.push_back(c);
  }

  return escaped;
}

bool is_rml_integer(std::string_view value) {
  if (value.empty()) {
    return false;
  }

  std::size_t index = 0;
  if (value[index] == '-') {
    ++index;
    if (index == value.size()) {
      return false;
    }
  }

  if (value[index] == '0') {
    return index + 1 == value.size();
  }
  if (!std::isdigit(static_cast<unsigned char>(value[index]))) {
    return false;
  }

  for (++index; index < value.size(); ++index) {
    if (!std::isdigit(static_cast<unsigned char>(value[index]))) {
      return false;
    }
  }
  return true;
}

bool is_rml_decimal(std::string_view value) {
  if (value.empty()) {
    return false;
  }

  std::size_t index = 0;
  if (value[index] == '-') {
    ++index;
    if (index == value.size()) {
      return false;
    }
  }

  if (value[index] == '0') {
    ++index;
  } else {
    if (!std::isdigit(static_cast<unsigned char>(value[index]))) {
      return false;
    }
    for (++index; index < value.size() && value[index] != '.'; ++index) {
      if (!std::isdigit(static_cast<unsigned char>(value[index]))) {
        return false;
      }
    }
  }

  if (index >= value.size() || value[index] != '.') {
    return false;
  }
  ++index;
  if (index == value.size()) {
    return false;
  }

  for (; index < value.size(); ++index) {
    if (!std::isdigit(static_cast<unsigned char>(value[index]))) {
      return false;
    }
  }
  return true;
}

std::string_view infer_literal_datatype(std::string_view rdf_term,
                                        std::string_view lang_tag,
                                        std::string_view data_type) {
  if (lang_tag != "None" || data_type != "None") {
    return data_type;
  }

  if (rdf_term == "true" || rdf_term == "false") {
    return "http://www.w3.org/2001/XMLSchema#boolean";
  }
  if (is_rml_integer(rdf_term)) {
    return "http://www.w3.org/2001/XMLSchema#integer";
  }
  if (is_rml_decimal(rdf_term)) {
    return "http://www.w3.org/2001/XMLSchema#decimal";
  }

  return data_type;
}

std::string expand_template_term(const std::string& term_map,
                                 const std::string& term_type,
                                 std::unordered_map<std::string, std::string>& map) {
  std::string result;
  expand_template_term_into(term_map, term_type, map, result);
  return result;
}

void expand_template_term_into(const std::string& term_map,
                               const std::string& term_type,
                               std::unordered_map<std::string, std::string>& map,
                               std::string& result) {
  result.clear();
  result.reserve(term_map.size());

  for (std::size_t i = 0; i < term_map.size();) {
    if (term_map[i] == '\\' && i + 1 < term_map.size() &&
        (term_map[i + 1] == '{' || term_map[i + 1] == '}')) {
      result.push_back(term_map[i + 1]);
      i += 2;
      continue;
    }

    if (term_map[i] != '{') {
      result.push_back(term_map[i]);
      ++i;
      continue;
    }

    const std::size_t placeholder_start = i;
    ++i;
    std::string match;
    bool closed = false;
    for (; i < term_map.size(); ++i) {
      if (term_map[i] == '\\' && i + 1 < term_map.size() &&
          (term_map[i + 1] == '{' || term_map[i + 1] == '}')) {
        match.push_back(term_map[i + 1]);
        ++i;
      } else if (term_map[i] == '}') {
        closed = true;
        ++i;
        break;
      } else {
        match.push_back(term_map[i]);
      }
    }

    if (!closed) {
      result.append(term_map, placeholder_start, std::string::npos);
      break;
    }

    auto it = map.find(match);
    if (it == map.end()) {
      continue;
    }
    if (term_type == "uri") {
      result += make_safe_iri(it->second, true);
    } else if (term_type == "iri") {
      result += make_safe_iri(it->second, false);
    } else {
      result += it->second;
    }
  }
}

void create_operator_into(const std::string& term_map,
                          const std::string& term_map_type,
                          const std::string& term_type,
                          const std::string& lang_tag,
                          const std::string& data_type,
                          const std::string& base_uri,
                          std::unordered_map<std::string, std::string>& map,
                          std::string& out,
                          std::string& scratch) {
  static const std::string kNone = "None";

  scratch.clear();
  std::string& rdf_storage = scratch;
  std::string_view rdf_term = term_map;
  const bool is_literal = term_type == "literal";

  auto normalize_iri_annotation = [&base_uri](std::string& annotation_value) {
    if (annotation_value == "None") {
      return;
    }
    if (!(annotation_value.starts_with("http://") || annotation_value.starts_with("https://"))) {
      annotation_value = base_uri + annotation_value;
    }
  };

  // Handle template
  if (term_map_type == "template") {
    const std::string* effective_lang_tag = &kNone;
    const std::string* effective_data_type = &kNone;
    std::string resolved_lang_tag;
    std::string resolved_data_type;
    if (is_literal) {
      resolved_lang_tag = resolve_annotation_value(lang_tag, map);
      resolved_data_type = resolve_annotation_value(data_type, map);
      normalize_iri_annotation(resolved_data_type);
      effective_lang_tag = &resolved_lang_tag;
      effective_data_type = &resolved_data_type;
    }

    if (term_map.find('{') != std::string::npos) {
      expand_template_term_into(term_map, term_type, map, rdf_storage);
      rdf_term = rdf_storage;
    }

    // Add base iri if needed
    if ((term_type == "uri" || term_type == "iri" || term_type == "unsafeiri") && !(rdf_term.starts_with("http://") || rdf_term.starts_with("https://"))) {
      if (rdf_term.data() != rdf_storage.data()) {
        rdf_storage.assign(rdf_term);
      }
      rdf_storage.insert(0, base_uri);
      rdf_term = rdf_storage;
    }

    handle_term_type_into(term_type, rdf_term, *effective_lang_tag, *effective_data_type, out);
    return;
  }
  // Handle reference
  else if (term_map_type == "reference") {
    auto value = map.find(term_map);
    rdf_term = value != map.end() ? std::string_view(value->second) : std::string_view{};
    const std::string* effective_lang_tag = &kNone;
    const std::string* effective_data_type = &kNone;
    std::string resolved_lang_tag;
    std::string resolved_data_type;

    if (is_literal) {
      resolved_lang_tag = resolve_annotation_value(lang_tag, map);
      resolved_data_type = resolve_annotation_value(data_type, map);
      if (resolved_data_type == kPlainLiteral) {
        resolved_data_type = "None";
      } else {
        normalize_iri_annotation(resolved_data_type);
        resolved_data_type = infer_literal_datatype(rdf_term, resolved_lang_tag, resolved_data_type);
      }
      effective_lang_tag = &resolved_lang_tag;
      effective_data_type = &resolved_data_type;
    }

    // Add base iri if needed
    if ((term_type == "uri" || term_type == "iri" || term_type == "unsafeiri") && !(rdf_term.starts_with("http://") || rdf_term.starts_with("https://"))) {
      rdf_storage.reserve(base_uri.size() + rdf_term.size());
      rdf_storage.append(base_uri);
      rdf_storage.append(rdf_term);
      rdf_term = rdf_storage;
    }

    handle_term_type_into(term_type, rdf_term, *effective_lang_tag, *effective_data_type, out);
    return;
  } else if (term_map_type == "constant") {
    const std::string* effective_lang_tag = &kNone;
    const std::string* effective_data_type = &kNone;
    std::string resolved_lang_tag;
    std::string resolved_data_type;
    if (is_literal) {
      resolved_lang_tag = resolve_annotation_value(lang_tag, map);
      resolved_data_type = resolve_annotation_value(data_type, map);
      normalize_iri_annotation(resolved_data_type);
      resolved_data_type = infer_literal_datatype(rdf_term, resolved_lang_tag, resolved_data_type);
      effective_lang_tag = &resolved_lang_tag;
      effective_data_type = &resolved_data_type;
    }
    handle_term_type_into(term_type, rdf_term, *effective_lang_tag, *effective_data_type, out);
    return;
  } else {
    std::cout << "Error: term map type not supported! Valid types are: 'template', 'reference', 'constant'. Received term map type: '" << term_map_type << "'" << " and term map '" << term_map << "'" << std::endl;
    exit(1);
  }
}

void create_operator_into(const std::string& term_map,
                          const std::string& term_map_type,
                          const std::string& term_type,
                          const std::string& lang_tag,
                          const std::string& data_type,
                          const std::string& base_uri,
                          std::unordered_map<std::string, std::string>& map,
                          std::string& out) {
  std::string scratch;
  create_operator_into(term_map, term_map_type, term_type, lang_tag, data_type, base_uri, map, out, scratch);
}

std::string create_operator(const std::string& term_map,
                            const std::string& term_map_type,
                            const std::string& term_type,
                            const std::string& lang_tag,
                            const std::string& data_type,
                            const std::string& base_uri,
                            std::unordered_map<std::string, std::string>& map) {
  std::string result;
  std::string scratch;
  create_operator_into(term_map, term_map_type, term_type, lang_tag, data_type, base_uri, map, result, scratch);
  return result;
}
//////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void handle_constant(const std::vector<std::string>& s_content, const std::vector<std::string>& p_content,
                     const std::vector<std::string>& o_content, const std::vector<std::string>& g_content,
                     const fs::path& output_file_name) {
  std::ofstream outputFile(output_file_name, std::ios::app);
  if (!outputFile) {
    std::cout << "Error: Unable to open file for writing." << std::endl;
    std::exit(1);
  }
  std::string subject, predicate, object, graph;
  subject = handle_term_type(s_content[2], s_content[0], "", "");
  predicate = handle_term_type(p_content[2], p_content[0], "", "");
  object = handle_term_type(o_content[2], o_content[0], o_content[3], o_content[4]);

  if (g_content.empty()) {
    outputFile << format_statement(subject, predicate, object);
  } else {
    graph = handle_term_type(g_content[2], g_content[0], "", "");
    outputFile << format_statement(subject, predicate, object, graph);
  }
}

void handle_constant_preformatted(const std::vector<std::string>& s_content, const std::vector<std::string>& p_content,
                                  const std::vector<std::string>& o_content, const std::vector<std::string>& g_content,
                                  const fs::path& output_file_name) {
  std::ofstream outputFile(output_file_name, std::ios::app);
  if (!outputFile) {
    std::cout << "Error: Unable to open file for writing." << std::endl;
    std::exit(1);
  }

  if (g_content.empty()) {
    outputFile << format_statement(s_content[0], p_content[0], o_content[0]);
  } else {
    outputFile << format_statement(s_content[0], p_content[0], o_content[0], g_content[0]);
  }
}

std::unordered_set<std::string> handle_constant_dependent(const std::vector<std::string>& s_content, const std::vector<std::string>& p_content,
                                                          const std::vector<std::string>& o_content, const std::vector<std::string>& g_content,
                                                          const fs::path& output_file_name, std::unordered_set<std::string>& unique_triple) {
  std::string subject, predicate, object, graph;
  subject = handle_term_type(s_content[2], s_content[0], "", "");
  predicate = handle_term_type(p_content[2], p_content[0], "", "");
  object = handle_term_type(o_content[2], o_content[0], o_content[3], o_content[4]);

  if (g_content.empty()) {
    std::string res = format_statement(subject, predicate, object);
    unique_triple.insert(res);
    return unique_triple;
  } else {
    graph = handle_term_type(g_content[2], g_content[0], "", "");

    std::string res = format_statement(subject, predicate, object, graph);
    unique_triple.insert(res);
    return unique_triple;
  }
}

std::unordered_set<std::string> handle_constant_preformatted_dependent(const std::vector<std::string>& s_content, const std::vector<std::string>& p_content,
                                                                       const std::vector<std::string>& o_content, const std::vector<std::string>& g_content,
                                                                       const fs::path& output_file_name, std::unordered_set<std::string>& unique_triple) {
  if (g_content.empty()) {
    std::string res = format_statement(s_content[0], p_content[0], o_content[0]);
    unique_triple.insert(res);
    return unique_triple;
  } else {
    std::string res = format_statement(s_content[0], p_content[0], o_content[0], g_content[0]);
    unique_triple.insert(res);
    return unique_triple;
  }
}
