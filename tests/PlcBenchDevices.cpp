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
    BenchCamera(Controller &controller, bool previewEnabled, int framesPerSecond)
        : controller_(controller), previewEnabled_(previewEnabled), interval_(1'000'000'000ns / framesPerSecond) {}

    Json initialize() override { return {{"synthetic", true}}; }

    void arm(const fs::path &) override {
        std::cout << "PLC START accepted. Simulating camera arming." << std::endl;
        std::this_thread::sleep_for(250ms);
    }

    void capture() override {
        if (!previewEnabled_) {
            std::this_thread::sleep_for(20ms);
            return;
        }
        std::this_thread::sleep_for(interval_);
        constexpr unsigned width = 320, height = 240;
        std::array<std::uint8_t, width * height> image;
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                const unsigned phase = (x + frame_ * 3) % width;
                image[y * width + x] = static_cast<std::uint8_t>((phase / 32 % 2 ? 80 : 0) + y * 2 / 3);
            }
        }
        ++frame_;
        controller_.offerPreview(image, width, height);
    }

    Json finish(std::uint64_t) override { return {{"synthetic", true}, {"matches_daq", true}}; }

private:
    Controller &controller_;
    bool previewEnabled_;
    std::chrono::nanoseconds interval_;
    unsigned frame_ = 0;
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
    const int previewFps = settings.value("synthetic_camera_fps", 100);
    if (previewFps < 1 || previewFps > 240)
        throw std::invalid_argument("synthetic_camera_fps must be between 1 and 240");
    std::unique_ptr<BenchCamera> camera;
    if (!settings.value("daq_only_commissioning", false))
        camera = std::make_unique<BenchCamera>(controller, settings.contains("manual_ops_ui"), previewFps);
    controller.serve(camera.get(), [](const fs::path &) { return std::make_unique<BenchDaq>(); }, [] {});
}
} // namespace acquisition
