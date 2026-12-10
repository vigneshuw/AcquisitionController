#include "Devices.hpp"
#include <cerrno>
#include <csignal>
#include <future>
#include <iostream>
#include <poll.h>
#include <unistd.h>

using namespace acquisition;
using namespace std::chrono_literals;
namespace {
volatile std::sig_atomic_t interrupted = 0;
void signalStop(int) { interrupted = 1; }

void command(Controller &controller, std::string line) {
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    if (line == "STATUS") {
        const auto status = controller.snapshot();
        std::cout << name(status.state) << ' ' << status.run << std::endl;
    } else if (line == "START" || line == "END") {
        const auto event = line == "START" ? Event::Start : Event::End;
        if (!controller.submit(event))
            std::cout << "Ignored " << line << std::endl;
    } else if (!line.empty())
        std::cerr << "Use START, END, or STATUS\n";
}
void console(Controller &controller, std::future<void> &worker) {
    std::string line;
    while (!interrupted && worker.wait_for(0ms) != std::future_status::ready) {
        pollfd fd{STDIN_FILENO, POLLIN, 0};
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
        if (n == 0)
            break;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                command(controller, line);
                line.clear();
            } else if (line.size() < 256)
                line += buf[i];
        }
    }
}
} // namespace
int main(int argc, char **argv) {
    if (argc != 3 || std::string_view(argv[1]) != "--config") {
        std::cerr << "Usage: AcquisitionController --config FILE\n";
        return argc == 2 && std::string_view(argv[1]) == "--help" ? 0 : 2;
    }
    try {
        std::signal(SIGINT, signalStop);
        std::signal(SIGTERM, signalStop);
        const auto settings = loadSettings(argv[2]);
        Controller controller(settings.at("ssd_root").get<std::string>(), settings);
        auto worker = std::async(std::launch::async, [&] { serveHardware(controller, settings); });
        try {
            console(controller, worker);
        } catch (...) {
            controller.submit(Event::Shutdown);
            throw;
        }
        controller.submit(Event::Shutdown);
        worker.get();
        return controller.snapshot().state == State::Fault ? 1 : 0;
    } catch (const std::exception &e) {
        std::cerr << "AcquisitionController: " << e.what() << '\n';
        return 1;
    }
}
