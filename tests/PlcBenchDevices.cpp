#include "Devices.hpp"
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <thread>

namespace acquisition {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

class BenchCamera final : public Camera {
public:
    Json initialize() override { return {{"synthetic", true}}; }

    void arm(const fs::path &) override {
        std::cout << "PLC START accepted. Simulating camera arming." << std::endl;
        std::this_thread::sleep_for(250ms);
    }

    void capture() override { std::this_thread::sleep_for(20ms); }

    Json finish(std::uint64_t) override { return {{"synthetic", true}, {"matches_daq", true}}; }
};

class BenchDaq final : public Daq {
public:
    void start() override { startedAt_ = Clock::now(); }
    void check() override {}

    void stop() override {
        std::cout << "Simulating DAQ stop and finalization." << std::endl;
        std::this_thread::sleep_for(250ms);
    }

    Json counts() const override {
        return {{"synthetic", true}, {"scans", 0}, {"values", 0}, {"overruns", 0},
                {"cache_overflows", 0}, {"partial_values_discarded", 0}};
    }

    std::optional<Telemetry> telemetry() const override {
        const auto window = (Clock::now() - startedAt_) / 100ms;
        if (window == 0)
            return std::nullopt;

        // Pass input volts through the production calibration and register encoder.
        Telemetry reading{{1, 2, 3, 4, 0.5, 1, 1.5, 2},
                          startedAt_ + window * 100ms, static_cast<std::uint64_t>(window)};
        if (window % 2 == 0) {
            for (auto &value : reading.means)
                value += 0.01;
        }
        return reading;
    }

private:
    Clock::time_point startedAt_{};
};
} // namespace

Json loadSettings(const fs::path &configFile) {
    std::ifstream stream(configFile);
    if (!stream)
        throw std::runtime_error("Cannot open bench configuration: " + configFile.string());
    Json settings = Json::parse(stream);
    auto &calibration = settings.at("modbus").at("calibration");
    const auto path = fs::path(calibration.get<std::string>());
    if (path.empty())
        throw std::invalid_argument("Bench calibration path is empty");
    calibration = (fs::absolute(configFile).parent_path() / path).lexically_normal().string();

    // A new root keeps bench manifests and inhibit markers out of production recording storage.
    auto pattern = (fs::temp_directory_path() / "acquisition-plc-bench-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
        throw std::system_error(errno, std::generic_category(), "Creating PLC bench directory");
    settings["ssd_root"] = pattern;
    settings["synthetic"] = true;
    return settings;
}

void serveAcquisition(Controller &controller, const Json &settings) {
    std::cout << "PLC BENCH MODE. Synthetic V/I. Test manifests: " << settings.at("ssd_root")
              << std::endl;
    BenchCamera camera;
    controller.serve(camera, [](const fs::path &) { return std::make_unique<BenchDaq>(); });
}
} // namespace acquisition
