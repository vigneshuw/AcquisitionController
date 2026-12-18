/** @file ManualOpsServer.hpp
 *  @brief Loopback HTTP server interface for the operator application.
 */
#pragma once

#include "Controller.hpp"

namespace acquisition {
/** @brief Serve the local operator app, status, preview, and melt approval endpoint. */
class ManualOpsServer {
public:
    /**
     * @brief Load the browser assets and start the loopback HTTP listener.
     * @param controller Acquisition controller that outlives the HTTP server.
     * @param settings Controller configuration containing the manual_ops_ui section.
     * @param configFile JSON file used to resolve the UI asset path.
     */
    ManualOpsServer(Controller &controller, const Json &settings, const fs::path &configFile);

    /** @brief Stop the HTTP listener and join its thread. */
    ~ManualOpsServer();

private:
    struct Server;
    std::unique_ptr<Server> server_;
};
} // namespace acquisition
