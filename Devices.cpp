#include "Devices.hpp"
#include "DaqClockRecording.hpp"
#include "idaq_interface.h"
#include <cmath>
#include <fstream>
#include <limits>

namespace acquisition {
namespace {
template <class T> T integer(const Json &obj, const char *field, T minimum) {
    const auto &v = obj.at(field);
    if (!v.is_number_integer() || v < minimum || v > std::numeric_limits<T>::max())
        throw std::invalid_argument(std::string("Invalid integer: ") + field);
    return v.get<T>();
}
double positive(const Json &obj, const char *key) {
    double value = obj.at(key).get<double>();
    if (!std::isfinite(value) || value <= 0)
        throw std::invalid_argument(std::string("Expected positive value for ") + key);
    return value;
}
IdaqConfig daqConfig(const Json &d) {
    IdaqConfig c;
    c.serverName = fs::path(d.at("server").get<std::string>()).wstring();
    c.deviceDescription = fs::path(d.at("device").get<std::string>()).wstring();
    c.profilePath = fs::path(d.at("profile").get<std::string>()).wstring();
    c.moduleIndex = integer<int>(d, "module_index", 0);
    c.startChannel = integer<int>(d, "start_channel", 0);
    c.channelCount = integer<int>(d, "channels", 1);
    c.sectionLength = integer<int>(d, "section_length", 1);
    c.clockRate = positive(d, "sample_rate_hz");
    c.acquisitionMode = AcquisitionMode::Manual;
    c.exportSampleClockOnPfp1 = true;
    c.streaming.enabled = false;
    return c;
}
template <class Action> auto cameraCall(Action action) {
    try {
        return action();
    } catch (BGAPI2::Exceptions::IException &e) {
        throw std::runtime_error(std::string(e.GetFunctionName().get()) + ": " +
                                 e.GetErrorDescription().get());
    }
}
class Cavitar final : public Camera {
    HardwareTriggeredAcquisition device_;
    CameraConfig config_;
    DaqClockConfig clock_;
    AppliedCameraConfig applied_{};
    std::unique_ptr<DaqClockRecording> recording_;

  public:
    Cavitar(const Json &c, double rate) {
        clock_ = {rate, integer<std::uint32_t>(c, "divisor", 1)};
        config_.frameRate = clock_.frameRate();
        const auto format = c.at("pixel_format").get<std::string>();
        if (format != "Mono8" && format != "Mono12")
            throw std::invalid_argument("pixel_format must be Mono8 or Mono12");
        config_.pixelFormat = format == "Mono8" ? PixelFormat::Mono8 : PixelFormat::Mono12;
        config_.exposureUs = positive(c, "exposure_us");
        config_.gainMultiplier = positive(c, "gain");
        config_.offsetX = integer<std::uint16_t>(c, "offset_x", 0);
        config_.offsetY = integer<std::uint16_t>(c, "offset_y", 0);
        config_.width = integer<std::uint16_t>(c, "width", 0);
        config_.height = integer<std::uint16_t>(c, "height", 0);
    }
    Json initialize() override {
        cameraCall([&] {
            device_.initializeDevice();
            applied_ = device_.configureDevice(config_);
        });
        return {{"width", applied_.width},
                {"height", applied_.height},
                {"offset_x", applied_.offsetX},
                {"offset_y", applied_.offsetY},
                {"exposure_us", applied_.exposureTime},
                {"gain", applied_.gainMultiplier},
                {"configured_rate_hz", applied_.actualFrameRate},
                {"trigger_rate_hz", clock_.frameRate()},
                {"pixel_format", applied_.pixelFormat == PixelFormat::Mono8 ? "Mono8" : "Mono12"}};
    }
    void arm(const fs::path &dir) override {
        cameraCall([&] {
            recording_ = std::make_unique<DaqClockRecording>(device_, dir, applied_, clock_, false);
        });
    }
    void capture() override {
        cameraCall([&] { recording_->captureOne(std::chrono::milliseconds(20)); });
    }
    Json finish(std::uint64_t scans) override {
        auto recording = std::move(recording_);
        auto s = cameraCall([&] { return recording->finish(scans); });
        return {{"expected_frames", s.expectedFrames},
                {"received_frames", s.receivedFrames},
                {"saved_frames", s.savedFrames},
                {"incomplete_frames", s.incompleteFrames},
                {"frame_id_discontinuities", s.frameIdDiscontinuities},
                {"matches_daq", s.matchesDaq()}};
    }
};
class VI final : public Daq {
    IdaqInterface device_;

  public:
    explicit VI(IdaqConfig config) : device_(std::move(config)) {}
    void start() override {
        if (!device_.startStreaming())
            throw std::runtime_error(device_.lastError());
    }
    void stop() override {
        if (!device_.stopStreaming())
            throw std::runtime_error(device_.lastError());
    }
    void check() override {
        if (device_.state() == IdaqState::Failed)
            throw std::runtime_error(device_.lastError());
    }
    Json counts() const override {
        return {{"scans", device_.framesLogged()},
                {"values", device_.valuesLogged()},
                {"overruns", device_.overrunCount()},
                {"cache_overflows", device_.cacheOverflowCount()},
                {"partial_values_discarded", device_.partialFrameValuesDiscarded()}};
    }
};
} // namespace
Json loadSettings(const fs::path &file) {
    std::ifstream stream(file);
    if (!stream)
        throw std::runtime_error("Cannot open configuration: " + file.string());
    Json config = Json::parse(stream);
    auto resolve = [&](Json &field) {
        auto path = fs::path(field.get<std::string>());
        if (path.empty())
            throw std::invalid_argument("Empty path in configuration");
        field = (fs::absolute(file).parent_path() / path).lexically_normal().string();
    };
    resolve(config.at("ssd_root"));
    auto &d = config.at("daq");
    resolve(d.at("profile"));
    if (!fs::is_regular_file(d.at("profile").get<std::string>()))
        throw std::runtime_error("Missing DAQNavi profile: " + d.at("profile").get<std::string>());
    d["mode"] = "Manual";
    d["pfp1_clock"] = true;
    d["zmq_enabled"] = false;
    config.at("camera")["illumination"] = false;
    return config;
}
void serveHardware(Controller &controller, const Json &settings) try {
    const auto config = daqConfig(settings.at("daq"));
    Cavitar camera(settings.at("camera"), config.clockRate);
    controller.serve(camera, [&](const fs::path &output) {
        auto run = config;
        run.outputPath = output;
        return std::make_unique<VI>(std::move(run));
    });
} catch (BGAPI2::Exceptions::IException &error) {
    throw std::runtime_error(std::string(error.GetFunctionName().get()) + ": " +
                             error.GetErrorDescription().get());
}
} // namespace acquisition
