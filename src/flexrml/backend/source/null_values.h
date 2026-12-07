#pragma once

#include <string>
#include <unordered_map>
#include <vector>

// The values that a source declares as missing with rml:null, by the path of
// the source. The pipeline fills the map before the execution starts, and the
// source readers only read it.
inline std::unordered_map<std::string, std::vector<std::string>> source_null_values;
