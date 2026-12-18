/** @file MeltDetails.hpp
 *  @brief Validation interface for submitted melt metadata.
 */
#pragma once
#include "Controller.hpp"

namespace acquisition {
/**
 * @brief Validate operator-provided composition, mass, melt count, and text fields.
 * @param payload JSON from the operator form.
 * @return The validated fields stored in melt.json.
 * @throws std::invalid_argument If a field fails validation.
 * @throws Json::exception If a required JSON field is missing or has an invalid type.
 */
Json validateMeltDetails(const Json &payload);
}
