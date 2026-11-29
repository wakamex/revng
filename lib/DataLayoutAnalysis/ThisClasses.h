#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <cstdint>
#include <map>
#include <string>

namespace dla {

/// The class of each function's first argument, by the function's entry
/// address, read from -dla-this-classes
const std::map<uint64_t, std::string> &thisClasses();

} // namespace dla
