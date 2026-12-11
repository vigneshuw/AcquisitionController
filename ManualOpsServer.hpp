#pragma once

#include "Controller.hpp"

namespace acquisition {
/** @brief Serve the local operator app and its read-only acquisition endpoints. */
class ManualOpsServer {
public:
    ManualOpsServer(const Controller &controller, const Json &settings, const fs::path &configFile);
    ~ManualOpsServer();

private:
    struct Server;
    std::unique_ptr<Server> server_;
};
} // namespace acquisition
