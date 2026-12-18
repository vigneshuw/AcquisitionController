/** @file Devices.cpp
 *  @brief Production adapters for the C350 camera and Advantech iDAQ.
 */
#include "Devices.hpp"
#include "DaqClockRecording.hpp"
#include "idaq_interface.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <libxml/parser.h>
#include <libxml/xpath.h>

namespace acquisition {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

/**
 * @brief Check that the Navigator profile matches the selected software-start configuration.
 * @param path Navigator XML file.
 * @param config Expected conversion, trigger, and recording settings.
 * @throws std::runtime_error If the profile cannot be inspected or a setting differs.
 */
void verifyDaqProfile(const fs::path &path, const IdaqConfig &config) {
    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
        xmlReadFile(path.c_str(), nullptr, XML_PARSE_NONET), xmlFreeDoc);
    if (!doc) throw std::runtime_error("Cannot parse DAQ profile: " + path.string());
    std::unique_ptr<xmlXPathContext, decltype(&xmlXPathFreeContext)> context(
        xmlXPathNewContext(doc.get()), xmlXPathFreeContext);
    if (!context) throw std::runtime_error("Cannot inspect DAQ profile");
    auto check = [&](int id, double expected, const char *name) {
        std::string query = "/DAQNavi/DaqAi[@ModuleIndex='" + std::to_string(config.moduleIndex) +
                            "']/Property[@ID='" + std::to_string(id) + "']/Value";
        std::unique_ptr<xmlXPathObject, decltype(&xmlXPathFreeObject)> value(
            xmlXPathEvalExpression(BAD_CAST query.c_str(), context.get()), xmlXPathFreeObject);
        if (!value || !value->nodesetval || value->nodesetval->nodeNr != 1 ||
            xmlXPathCastToNumber(value.get()) != expected)
            throw std::runtime_error("DAQ profile mismatch for " + std::string(name) +
                                     " in " + path.string());
    };
    check(63, config.startChannel, "first channel");
    check(64, config.channelCount, "channel count");
    check(61, 1, "internal clock");
    check(62, config.clockRate, "clock rate");
    check(68, 0, "Trigger source None");
    check(73, 0, "Trigger1 source None");
    check(390, config.sectionLength, "section length");
    check(391, 0, "continuous section count");
    check(349, 1, "cycle count");
}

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
    // Case 2 starts and stops the DAQ in software and clocks the camera from PFP1.
    c.acquisitionMode = AcquisitionMode::Manual;
    c.exportSampleClockOnPfp1 = d.at("pfp1_clock").get<bool>();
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
    std::unique_ptr<HardwareTriggeredAcquisition> device_;
    std::string serial_;
    const bool illumination_;
    CameraConfig config_;
    DaqClockConfig clock_;
    AppliedCameraConfig applied_{};
    std::unique_ptr<DaqClockRecording> recording_;
    std::function<void(const Frame &)> observe_;
    Clock::time_point lastFrameOrLinkCheck_{};

  public:
    Cavitar(const Json &c, double rate, Controller &controller, bool previewEnabled)
        : serial_(c.value("serial", std::string{})), illumination_(c.at("illumination").get<bool>()) {
        observe_ = [this, &controller, previewEnabled](const Frame &frame) {
            lastFrameOrLinkCheck_ = Clock::now();
            if (previewEnabled)
                controller.offerPreview(frame.pixels, frame.width, frame.height,
                                        frame.pixelFormat == PixelFormat::Mono12);
        };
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
        device_.reset();
        std::unique_ptr<HardwareTriggeredAcquisition> device;
        try {
            cameraCall([&] {
                device = std::make_unique<HardwareTriggeredAcquisition>();
                device->initializeDevice(serial_);
                serial_ = device->serialNumber();
            });
        } catch (const std::runtime_error &error) {
            throw DeviceUnavailable(error.what());
        }
        try {
            applied_ = cameraCall([&] { return device->configureDevice(config_); });
        } catch (const std::runtime_error &) {
            // A configuration error still faults if the device can answer a live read.
            try {
                cameraCall([&] { device->checkConnection(); });
            } catch (const std::runtime_error &error) {
                throw DeviceUnavailable(error.what());
            }
            throw;
        }
        device_ = std::move(device);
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
    void checkIdle() override {
        try {
            cameraCall([&] { device_->checkConnection(); });
        } catch (const std::runtime_error &error) {
            // Publish the offline state first. The next attempt releases this session.
            throw DeviceUnavailable(error.what());
        }
    }
    void arm(const fs::path &dir) override {
        cameraCall([&] {
            recording_ = std::make_unique<DaqClockRecording>(*device_, dir, applied_, clock_, illumination_);
        });
        lastFrameOrLinkCheck_ = Clock::now();
    }
    void capture() override {
        cameraCall([&] { recording_->captureOne(20ms, observe_); });
        const auto now = Clock::now();
        if (now - lastFrameOrLinkCheck_ >= 1s) {
            // With a quiet trigger clock the stream can time out even on a connected camera.
            // Read the link only when frames stop so normal capture is unaffected.
            lastFrameOrLinkCheck_ = now;
            try {
                cameraCall([&] { device_->checkConnection(); });
            } catch (...) {
                recording_.reset();
                throw;
            }
        }
    }
    Json finish(std::uint64_t scans) override {
        // Keep finalization and destruction on the camera worker, including when finish throws.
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
    std::chrono::duration<double> progressTimeout_;
    IdaqInterface device_;
    Clock::time_point lastProgress_{};
    std::uint64_t lastScanCount_ = 0;

  public:
    explicit VI(IdaqConfig config)
        : progressTimeout_(std::max(3.0, 4.0 * config.sectionLength / config.clockRate)),
          device_(std::move(config)) {}
    void start() override {
        if (!device_.startStreaming())
            throw std::runtime_error(device_.lastError());
        lastProgress_ = Clock::now();
    }
    void stop() override {
        if (!device_.stopStreaming())
            throw std::runtime_error(device_.lastError());
    }
    void check() override {
        if (device_.state() == IdaqState::Failed)
            throw std::runtime_error(device_.lastError());
        const auto scanCount = device_.framesLogged();
        const auto now = Clock::now();
        if (scanCount != lastScanCount_) {
            lastScanCount_ = scanCount;
            lastProgress_ = now;
        } else if (now - lastProgress_ >= progressTimeout_) {
            throw std::runtime_error("No new DAQ scans while recording");
        }
    }
    std::optional<Telemetry> telemetry() const override {
        const auto window = device_.latestScanAverage();
        if (!window || window->channels.size() != 8)
            return std::nullopt;
        Telemetry reading{{}, window->receivedAt, window->sequence};
        std::copy(window->channels.begin(), window->channels.end(), reading.means.begin());
        return reading;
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
    if (config.contains("modbus"))
        resolve(config.at("modbus").at("calibration"));
    auto &d = config.at("daq");
    resolve(d.at("profile"));
    d["mode"] = "Manual";
    const bool daqOnly = config.value("daq_only_commissioning", false);
    d["pfp1_clock"] = !daqOnly;
    d["zmq_enabled"] = false;
    if (!daqOnly) {
        auto &camera = config.at("camera");
        if (!camera.contains("illumination"))
            camera["illumination"] = false;
        if (!camera.at("illumination").is_boolean())
            throw std::invalid_argument("camera.illumination must be true or false");
    }
    return config;
}
void serveAcquisition(Controller &controller, const Json &settings) try {
    const auto profile = settings.at("daq").at("profile").get<std::string>();
    if (!fs::is_regular_file(profile))
        throw std::runtime_error("Missing DAQNavi profile: " + profile);
    auto config = daqConfig(settings.at("daq"));
    const bool plcMode = settings.contains("modbus");
    if (plcMode) {
        const double scans = config.clockRate / 10.0;
        if (config.startChannel != 0 || config.channelCount != 8 || scans < 1 ||
            scans > std::numeric_limits<int>::max() || scans != std::floor(scans))
            throw std::invalid_argument("Modbus requires CH0–CH7 and an integral number of scans per 100 ms");
        // Use complete scan counts for each 100 ms window so averaging spans driver callbacks.
        config.averageWindowScans = static_cast<std::size_t>(scans);
    }
    std::unique_ptr<Cavitar> camera;
    if (settings.value("daq_only_commissioning", false)) {
        std::cout << "DAQ-only commissioning. Camera skipped." << std::endl;
    } else {
        camera = std::make_unique<Cavitar>(settings.at("camera"), config.clockRate, controller,
                                           settings.contains("manual_ops_ui"));
    }
    controller.serve(camera.get(), [&](const fs::path &output) {
        verifyDaqProfile(profile, config);
        auto run = config;
        run.outputPath = output;
        return std::make_unique<VI>(std::move(run));
    }, [&] {
        // Use a fresh login; initializeIdle on an already configured SDK handle can return cached success.
        verifyDaqProfile(profile, config);
        IdaqInterface daq(config);
        if (daq.initializeIdle())
            return;
        const auto error = "DAQ initialization: " + daq.lastError();
        if (daq.lastErrorWasConnectionFailure())
            throw DeviceUnavailable(error);
        throw std::runtime_error(error);
    });
} catch (BGAPI2::Exceptions::IException &error) {
    throw std::runtime_error(std::string(error.GetFunctionName().get()) + ": " +
                             error.GetErrorDescription().get());
}
} // namespace acquisition
