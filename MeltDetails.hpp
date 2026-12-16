#pragma once
#include "Controller.hpp"

namespace acquisition {
// Validate the operator payload and return only the fields stored in melt.json.
Json validateMeltDetails(const Json &payload);
}
