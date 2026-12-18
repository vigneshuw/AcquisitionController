/** @file Devices.hpp
 *  @brief Device adapter entry points implemented by the hardware and bench executables.
 */
#pragma once
#include "Controller.hpp"
namespace acquisition {
/**
 * @brief Load the controller configuration and resolve file paths.
 * @param configFile JSON settings file. Relative paths are based on its directory.
 * @return Parsed settings for the linked device adapters.
 */
Json loadSettings(const fs::path &configFile);

/**
 * @brief Run the controller using the device adapters linked into this executable.
 * @param controller Controller to run on the camera-owning thread.
 * @param settings Resolved settings returned by loadSettings().
 */
void serveAcquisition(Controller &controller, const Json &settings);
} // namespace acquisition
