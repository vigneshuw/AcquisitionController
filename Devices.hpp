#pragma once
#include "Controller.hpp"
namespace acquisition {
Json loadSettings(const fs::path &configFile);
void serveHardware(Controller &, const Json &);
} // namespace acquisition
