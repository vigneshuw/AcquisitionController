/** @file ManualOpsServer.cpp
 *  @brief Operator UI assets and HTTP handlers for status, preview, and melt approval.
 */
#include "ManualOpsServer.hpp"
#include "MeltDetails.hpp"
#include <array>
#include <fstream>
#include <httplib.h>
#include <iostream>
#include <iterator>
#include <sys/socket.h>
#include <thread>

namespace acquisition {
namespace {
using namespace std::chrono_literals;

Json deviceJson(const DeviceStatus &device) {
    const char *connection = "not_checked";
    switch (device.connection) {
    case DeviceConnection::NotChecked: break;
    case DeviceConnection::Connected: connection = "connected"; break;
    case DeviceConnection::LastCheckPassed: connection = "last_check_passed"; break;
    case DeviceConnection::Acquiring: connection = "acquiring"; break;
    case DeviceConnection::Offline: connection = "offline"; break;
    case DeviceConnection::Fault: connection = "fault"; break;
    case DeviceConnection::Skipped: connection = "skipped"; break;
    }
    return {{"connection", connection}, {"error", device.error}};
}
struct Asset {
    const char *name;
    const char *mime;
};
constexpr std::array assets{
    Asset{"index.html", "text/html; charset=utf-8"},
    Asset{"styles.css", "text/css; charset=utf-8"},
    Asset{"app.js", "text/javascript; charset=utf-8"},
    Asset{"melt-form.js", "text/javascript; charset=utf-8"},
};
} // namespace

struct ManualOpsServer::Server {
    httplib::Server http;
    std::jthread thread;

    ~Server() { http.stop(); }
};

ManualOpsServer::ManualOpsServer(Controller &controller, const Json &settings,
                                 const fs::path &configFile)
    : server_(std::make_unique<Server>()) {
    const auto &config = settings.at("manual_ops_ui");
    const auto portConfig = config.value("port", Json(8080));
    if (!portConfig.is_number_integer() || portConfig < 1 || portConfig > 65535)
        throw std::invalid_argument("manual_ops_ui.port must be an integer between 1 and 65535");
    const auto port = portConfig.get<int>();
    const auto rootSetting = config.at("asset_root").get<std::string>();
    if (rootSetting.empty())
        throw std::invalid_argument("manual_ops_ui.asset_root must point to the UI directory");
    const auto root = fs::absolute(configFile).parent_path() / rootSetting;
    const auto host = "127.0.0.1:" + std::to_string(port);
    const bool synthetic = settings.value("synthetic", false);
    auto &http = server_->http;
    // Permit quick restarts while keeping one operator UI per address and port.
    http.set_socket_options([](socket_t socket) {
        const int enabled = 1;
        ::setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    });
    http.new_task_queue = [] { return new httplib::ThreadPool(4, 8); };
    http.set_read_timeout(1s);
    http.set_write_timeout(1s);
    http.set_keep_alive_timeout(1);
    http.set_payload_max_length(65536);
    http.set_default_headers({
        {"Cache-Control", "no-store"},
        {"Content-Security-Policy", "default-src 'self'; object-src 'none'; frame-ancestors 'none'; form-action 'none'"},
        {"X-Content-Type-Options", "nosniff"},
    });
    http.set_pre_routing_handler([host](const auto &request, auto &response) {
        if (request.get_header_value("Host") == host)
            return httplib::Server::HandlerResponse::Unhandled;
        response.status = 403;
        return httplib::Server::HandlerResponse::Handled;
    });
    for (const auto &asset : assets) {
        std::ifstream file(root / asset.name, std::ios::binary);
        if (!file)
            throw std::runtime_error("Cannot open manual ops asset: " + (root / asset.name).string());
        std::string content{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        const auto route = std::string(asset.name) == "index.html" ? "/" : "/" + std::string(asset.name);
        http.Get(route, [content = std::move(content), mime = asset.mime](const auto &, auto &response) {
            response.set_content(content, mime);
        });
    }
    http.Get("/api/status", [&controller, synthetic](const auto &, auto &response) {
        const auto status = controller.operatorSnapshot();
        Json body = {{"state", name(status.state)}, {"run_id", status.runId},
                           {"camera", deviceJson(status.camera)}, {"daq", deviceJson(status.daq)},
                           {"synthetic", synthetic}, {"operator_approval", status.operatorApproval},
                           {"request_id", status.requestId}};
        if (status.operatorApproval)
            body["clear_to_melt"] = status.state == State::Recording;
        response.set_content(body.dump(-1, ' ', false, Json::error_handler_t::replace), "application/json");
    });
    http.Post("/api/melt", [&controller, host](const httplib::Request &req, httplib::Response &res) {
        const auto error = [&](int code, const std::string &message) {
            res.status = code;
            res.set_content(Json{{"error", message}}.dump(), "application/json");
        };
        if (req.has_header("Origin") && req.get_header_value("Origin") != "http://" + host)
            return error(403, "Invalid submission origin");
        if (req.get_header_value("Content-Type") != "application/json")
            return error(415, "Expected application/json");
        try {
            const auto payload = Json::parse(req.body);
            auto id = payload.at("request_id").get<std::string>();
            const auto details = validateMeltDetails(payload);
            if (!controller.approve(id, details))
                return error(409, "This request is no longer waiting for these details");
            res.status = 202;
            res.set_content(Json{{"request_id", id}}.dump(), "application/json");
        } catch (const Json::exception &) {
            error(400, "Missing or invalid melt fields");
        } catch (const std::invalid_argument &e) {
            error(400, e.what());
        }
    });
    http.Get("/api/preview/frame", [&controller](const auto &request, auto &response) {
        const auto frame = controller.previewFrame();
        if (!frame) {
            response.status = 204;
            return;
        }
        const auto sequence = std::to_string(frame->sequence);
        response.set_header("X-Frame-Sequence", sequence);
        response.set_header("X-Run-Id", frame->runId);
        if (request.get_param_value("after") == sequence) {
            response.status = 204;
            return;
        }
        response.set_header("X-Frame-Width", std::to_string(frame->width));
        response.set_header("X-Frame-Height", std::to_string(frame->height));
        response.set_content(frame->pixels, "application/octet-stream");
    });
    if (!http.bind_to_port("127.0.0.1", port))
        throw std::runtime_error("Cannot bind the manual ops UI to " + host +
                                 ". Check whether a controller or synthetic bench is already listening.");
    server_->thread = std::jthread([&http] {
        if (!http.listen_after_bind())
            std::cerr << "Manual ops HTTP listener stopped unexpectedly.\n";
    });
    http.wait_until_ready();
    std::cout << "Manual ops UI at http://" << host << '/' << std::endl;
}

ManualOpsServer::~ManualOpsServer() = default;
} // namespace acquisition
