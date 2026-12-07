#pragma once

#include <string>
#include <vector>

// The empty field is a missing value. Every other value is missing only if
// the source declares it with rml:null, which the source readers turn into the
// empty field.
inline std::vector<std::string> values_to_skip = {""};
inline bool continue_on_error = false;