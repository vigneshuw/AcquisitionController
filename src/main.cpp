/** @file main.cpp
 *  @brief Common executable entry point for the hardware controller and simulated bench.
 */
#include "Devices.hpp"
#include "PlcServer.hpp"
#ifdef ACQUISITION_MANUAL_OPS_UI
#include "ManualOpsServer.hpp"
#endif
#include <cerrno>
#include <csignal>
#include <future>
#include <iostream>
#include <poll.h>
#include <thread>
#include <unistd.h>

using namespace acquisition;
using namespace std::chrono_literals;
namespace {
volatile std::sig_atomic_t interrupted = 0;
void signalStop(int) { interrupted = 1; }

void command(Controller &controller, std::string line, bool plcMode) {
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    if (line == "STATUS") {
        const auto status = controller.snapshot();
        std::cout << name(status.state) << ' ' << status.run << std::endl;
    } else if (line == "START" && plcMode) {
        std::cout << "START is controlled by the PLC." << std::endl;
    } else if (line == "START" || line == "END") {
        const auto event = line == "START" ? Event::Start : Event::End;
        if (!controller.submit(event))
            std::cout << "Ignored " << line << std::endl;
    } else if (!line.empty())
        std::cerr << "Use START, END, or STATUS\n";
}
void console(Controller &controller, std::future<void> &worker, std::future<void> &network,
             bool operatorUi) {
    const bool plcMode = network.valid();
    bool inputOpen = true;
    std::string line;
    while (!interrupted) {
        if (worker.valid() && worker.wait_for(0ms) == std::future_status::ready) {
            try {
                worker.get();
            } catch (const std::exception &error) {
                if (!plcMode && !operatorUi)
                    throw;
                std::cerr << "Acquisition worker: " << error.what() << std::endl;
            }
            // Keep the PLC inhibit and operator diagnostics readable after a hardware fault.
            if (!plcMode && !operatorUi)
                return;
        }
        if (plcMode && network.wait_for(0ms) == std::future_status::ready) {
            network.get();
            return;
        }
        pollfd fd{inputOpen ? STDIN_FILENO : -1, POLLIN, 0};
        const int ready = ::poll(&fd, 1, 50);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            throw std::system_error(errno, std::generic_category(), "poll");
        if (ready == 0)
            continue;
        char buf[256];
        auto n = ::read(fd.fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            throw std::system_error(errno, std::generic_category(), "read stdin");
        if (n == 0) {
            if (!plcMode)
                break;
            // Headless PLC mode continues serving after stdin closes.
            inputOpen = false;
            continue;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                command(controller, line, plcMode);
                line.clear();
            } else if (line.size() < 256)
                line += buf[i];
        }
    }
}
} // namespace
/**
 * @brief Start the configured acquisition worker and optional PLC and UI servers.
 * @param argc Number of command-line arguments.
 * @param argv Arguments containing --config FILE and optional --ack-fault.
 * @return 0 for normal shutdown or help, 1 for a fault, or 2 for incorrect command-line syntax.
 */
int main(int argc, char **argv) {
    const bool acknowledge = argc == 4 && std::string_view(argv[3]) == "--ack-fault";
    if ((argc != 3 && !acknowledge) || std::string_view(argv[1]) != "--config") {
        std::cerr << "Usage: " << argv[0] << " --config FILE [--ack-fault]\n";
        return argc == 2 && std::string_view(argv[1]) == "--help" ? 0 : 2;
    }
    try {
        std::signal(SIGINT, signalStop);
        std::signal(SIGTERM, signalStop);
        const auto settings = loadSettings(argv[2]);
        const bool plcMode = settings.contains("modbus");
        const bool operatorUi = settings.contains("manual_ops_ui");
        if (acknowledge && !plcMode)
            throw std::invalid_argument("--ack-fault requires PLC mode");
        Controller controller(settings.at("ssd_root").get<std::string>(), settings, plcMode, acknowledge);
#ifdef ACQUISITION_MANUAL_OPS_UI
        std::unique_ptr<ManualOpsServer> ui;
        if (operatorUi)
            ui = std::make_unique<ManualOpsServer>(controller, settings, argv[2]);
#else
        if (operatorUi)
            throw std::invalid_argument("Rebuild with ACQUISITION_MANUAL_OPS_UI=ON to enable manual_ops_ui");
#endif
        std::unique_ptr<PlcServer> server;
        std::future<void> network;
        std::jthread networkThread;
        if (plcMode) {
            server = std::make_unique<PlcServer>(controller, loadPlcSettings(settings.at("modbus")));
            std::cout << "Modbus TCP listening on port " << server->port() << std::endl;
            std::packaged_task<void(std::stop_token)> task([&](std::stop_token stop) { server->serve(stop); });
            network = task.get_future();
            networkThread = std::jthread([task = std::move(task)](std::stop_token stop) mutable { task(stop); });
        }
        auto worker = std::async(std::launch::async, [&] {
            try {
                serveAcquisition(controller, settings);
            } catch (...) {
                if (controller.plcSnapshot().state != State::Fault)
                    controller.initializationFailed();
                throw;
            }
        });
        try {
            console(controller, worker, network, operatorUi);
        } catch (...) {
            controller.submit(Event::Shutdown);
            throw;
        }
        controller.submit(Event::Shutdown);
        if (worker.valid())
            worker.get();
        return controller.snapshot().state == State::Fault ? 1 : 0;
    } catch (const std::exception &e) {
        std::cerr << fs::path(argv[0]).filename().string() << ": " << e.what() << '\n';
        return 1;
    }
}
