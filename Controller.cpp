#include "Controller.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <future>
#include <iostream>
#include <string_view>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace acquisition {
using namespace std::chrono_literals;
namespace {
constexpr auto previewInterval = 33'333'334ns;
constexpr unsigned maxPreviewWidth = 960;
constexpr unsigned maxPreviewHeight = 720;
constexpr auto idleCheckInterval = 2s;
constexpr auto idleCheckValidity = 4s;

auto nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
fs::path reserve(const fs::path &root) {
    const auto stem = "run-" + std::to_string(nowMs());
    for (unsigned n = 0;; ++n) {
        auto path = root / (stem + "-" + std::to_string(n));
        if (fs::create_directory(path))
            return path;
    }
}
void persist(const fs::path &dir, const Json &result) {
    std::ofstream out;
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.open(dir / "run.json.tmp");
    out << result.dump(2) << '\n';
    out.close();
    // Publish the complete manifest in one rename so readers see a whole JSON document.
    fs::rename(dir / "run.json.tmp", dir / "run.json");
}
} // namespace
const char *name(State state) {
    switch (state) {
    case State::Initializing:
        return "Initializing";
    case State::Ready:
        return "Ready";
    case State::Arming:
        return "Arming";
    case State::Recording:
        return "Recording";
    case State::Finalizing:
        return "Finalizing";
    case State::Fault:
        return "Fault";
    case State::Stopped:
        return "Stopped";
    case State::WaitingForDevices:
        return "WaitingForDevices";
    }
    return "Unknown";
}
Controller::Controller(fs::path root, Json settings, bool plcMode, bool acknowledge)
    : acknowledge_(acknowledge), root_(std::move(root)), settings_(std::move(settings)),
      previewEnabled_(settings_.contains("manual_ops_ui")) {
    if (previewEnabled_) {
        double divisor = 1.0;
        double rate = settings_.value("synthetic_camera_fps", 0.0);
        if (settings_.contains("camera") && settings_.contains("daq")) {
            divisor = settings_.at("camera").value("divisor", 0.0);
            rate = settings_.at("daq").value("sample_rate_hz", 0.0);
        }
        if (divisor > 0 && rate > 0)
            previewMaxAge_ = std::chrono::duration<double>(std::max(0.75, 3.0 * (divisor / rate)));
    }
    if (!plcMode)
        return;
    storageLock_ = ::open((root_ / ".plc-controller.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (storageLock_ == -1)
        throw std::system_error(errno, std::generic_category(), "Opening PLC controller lock");
    if (::flock(storageLock_, LOCK_EX | LOCK_NB) == -1) {
        const int error = errno;
        ::close(storageLock_);
        throw std::system_error(error, std::generic_category(), "Locking PLC recording root");
    }
}
Controller::~Controller() {
    if (storageLock_ != -1)
        ::close(storageLock_);
}
fs::path Controller::inhibitPath() const {
    return root_ / ".melt-inhibit";
}
void Controller::setInhibit(bool active) {
    if (storageLock_ == -1)
        return;
    if (active) {
        const int file = ::open(inhibitPath().c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
        if (file == -1)
            throw std::system_error(errno, std::generic_category(), "Creating melt inhibit");
        ::close(file);
    } else {
        fs::remove(inhibitPath());
    }
    // Sync the directory entry so the marker survives a restart.
    const int dir = ::open(root_.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (dir == -1)
        throw std::system_error(errno, std::generic_category(), "Opening melt inhibit directory");
    const int result = ::fsync(dir);
    const int error = errno;
    ::close(dir);
    if (result != 0)
        throw std::system_error(error, std::generic_category(), "Synchronizing melt inhibit");
}

bool Controller::submit(Event event, std::optional<std::uint64_t> deviceGeneration) {
    std::unique_lock lock(mutex_);
    if (shutdown_)
        return false;
    if (event == Event::Start) {
        if (idleState() != State::Ready || (deviceGeneration && *deviceGeneration != deviceGeneration_))
            return false;
        status_.state = State::Arming;
        status_.run.clear();
        telemetry_.reset();
        preview_.reset();
        ending_ = false;
    } else if (event == Event::End) {
        if (ending_ || (status_.state != State::Arming && status_.state != State::Recording))
            return false;
        ending_ = true;
    } else {
        shutdown_ = true;
        ending_ = true;
    }
    changed_.notify_all();
    return true;
}
Snapshot Controller::snapshot() const {
    std::lock_guard lock(mutex_);
    return status_;
}
PlcSnapshot Controller::plcSnapshot() const {
    std::lock_guard lock(mutex_);
    if (faulted_ || status_.state == State::Fault)
        return {State::Fault, std::nullopt, deviceGeneration_};
    return {idleState(), telemetry_, deviceGeneration_};
}
State Controller::idleState() const {
    const auto state = status_.state;
    if (state == State::Ready || state == State::Initializing || state == State::WaitingForDevices) {
        if (shutdown_)
            return State::Stopped;
        if (state == State::Ready && std::chrono::steady_clock::now() >= idleChecksValidUntil_)
            return State::WaitingForDevices;
    }
    return state;
}
State Controller::operatorState() const {
    if (faulted_ || status_.state == State::Fault)
        return State::Fault;
    if (ending_ && (status_.state == State::Arming || status_.state == State::Recording))
        return State::Finalizing;
    return idleState();
}
OperatorSnapshot Controller::operatorSnapshot() const {
    std::lock_guard lock(mutex_);
    const auto state = operatorState();
    const bool active = state == State::Arming || state == State::Recording || state == State::Finalizing;
    return {state, active ? status_.run.filename().string() : std::string{}, cameraStatus_, daqStatus_};
}
std::shared_ptr<const PreviewFrame> Controller::previewFrame() const {
    std::lock_guard lock(mutex_);
    if (operatorState() != State::Recording || !preview_ ||
        std::chrono::steady_clock::now() - preview_->publishedAt > previewMaxAge_)
        return {};
    return preview_;
}
void Controller::offerPreview(std::span<const std::uint8_t> pixels, std::size_t width,
                              std::size_t height, bool mono12) noexcept try {
    if (!previewEnabled_)
        return;
    const unsigned bytesPerPixel = mono12 ? 2 : 1;
    if (!width || !height || pixels.size() / bytesPerPixel / width < height)
        return;
    std::unique_lock firstLock(mutex_, std::try_to_lock);
    if (!firstLock || operatorState() != State::Recording ||
        std::chrono::steady_clock::now() - lastPreviewPublished_ < previewInterval)
        return;
    auto runId = status_.run.filename().string();
    firstLock.unlock();

    const double scale = std::min({1.0, double(maxPreviewWidth) / width, double(maxPreviewHeight) / height});
    const auto columns = std::max(1u, static_cast<unsigned>(width * scale));
    const auto rows = std::max(1u, static_cast<unsigned>(height * scale));
    auto frame = std::make_shared<PreviewFrame>();
    frame->runId = std::move(runId);
    frame->width = columns;
    frame->height = rows;
    if (!mono12 && columns == width && rows == height) {
        frame->pixels.assign(reinterpret_cast<const char *>(pixels.data()), columns * rows);
    } else {
        frame->pixels.resize(columns * rows);
        std::array<std::size_t, maxPreviewWidth> sourceColumns;
        for (unsigned x = 0; x < columns; ++x)
            sourceColumns[x] = (x * width / columns) * bytesPerPixel;
        const auto *sourcePixels = pixels.data();
        auto *displayPixels = frame->pixels.data();
        for (unsigned y = 0; y < rows; ++y) {
            const auto sourceRow = (y * height / rows) * width * bytesPerPixel;
            for (unsigned x = 0; x < columns; ++x) {
                const auto source = sourceRow + sourceColumns[x];
                const auto value = mono12 ? ((sourcePixels[source] >> 4) | ((sourcePixels[source + 1] & 0xf) << 4))
                                          : sourcePixels[source];
                *displayPixels++ = static_cast<char>(value);
            }
        }
    }

    std::unique_lock lastLock(mutex_, std::try_to_lock);
    if (!lastLock || operatorState() != State::Recording || status_.run.filename() != frame->runId)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (now - lastPreviewPublished_ < previewInterval)
        return;
    frame->sequence = ++previewSequence_;
    frame->publishedAt = now;
    lastPreviewPublished_ = now;
    preview_ = std::move(frame);
} catch (...) {
    // A failed preview copy can be dropped independently of the recording.
}
void Controller::initializationFailed() {
    {
        std::lock_guard lock(mutex_);
        faulted_ = true;
        status_.state = State::Fault;
    }
    setInhibit(true);
}
void Controller::serve(Camera &camera, const MakeDaq &makeDaq,
                       const std::function<void()> &checkDaq) try {
    if (!fs::is_directory(root_))
        throw std::runtime_error("Recording root must exist: " + root_.string());
    bool inhibited = storageLock_ != -1 && fs::exists(inhibitPath());
    if (inhibited && !acknowledge_) {
        std::lock_guard lock(mutex_);
        status_.state = State::Fault;
        std::cerr << "Melt inhibited. Restart with --ack-fault after operator recovery." << std::endl;
        return;
    }
    auto checkDevice = [this](DeviceStatus &status, DeviceConnection connected, const auto &check) {
        try {
            check();
            std::lock_guard lock(mutex_);
            status = {connected, {}};
            return true;
        } catch (const DeviceUnavailable &error) {
            std::lock_guard lock(mutex_);
            status = {DeviceConnection::Offline, error.what()};
            if (status_.state != State::WaitingForDevices) {
                ++deviceGeneration_;
                status_.state = State::WaitingForDevices;
            }
            return false;
        } catch (const std::exception &error) {
            std::lock_guard lock(mutex_);
            status = {DeviceConnection::Fault, error.what()};
            throw;
        }
    };
    Json applied;
    bool cameraConnected = false;
    std::unique_lock lock(mutex_);
    while (!shutdown_ || status_.state == State::Arming) {
        const auto checksValidUntil = std::chrono::steady_clock::now() + idleCheckValidity;
        lock.unlock();
        cameraConnected = checkDevice(cameraStatus_, DeviceConnection::Connected, [&] {
            if (cameraConnected)
                camera.checkIdle();
            else
                applied = camera.initialize();
        });
        const bool daqConnected = !checkDaq ||
            checkDevice(daqStatus_, DeviceConnection::LastCheckPassed, checkDaq);
        lock.lock();
        if (shutdown_ && status_.state != State::Arming)
            break;
        if (cameraConnected && daqConnected) {
            if (std::chrono::steady_clock::now() >= checksValidUntil) {
                // A stalled probe cannot authorize a run using an old result from the other device.
                if (status_.state != State::WaitingForDevices) {
                    ++deviceGeneration_;
                    status_.state = State::WaitingForDevices;
                }
                changed_.wait_for(lock, idleCheckInterval, [&] { return shutdown_; });
                continue;
            }
            // An explicitly acknowledged inhibit is cleared only after both devices are checked.
            if (inhibited) {
                lock.unlock();
                setInhibit(false);
                lock.lock();
                inhibited = false;
            }
            idleChecksValidUntil_ = checksValidUntil;
            if (status_.state == State::Arming) {
                lock.unlock();
                cycle(camera, makeDaq, applied);
                lock.lock();
                if (status_.state == State::Fault)
                    return;
                continue;
            }
            if (status_.state == State::WaitingForDevices)
                ++deviceGeneration_;
            if (status_.state != State::Ready) {
                status_.state = State::Ready;
                std::cout << (storageLock_ == -1 ? "Ready. Enter START or END." : "Ready for PLC commands.")
                          << std::endl;
            }
        }
        changed_.wait_for(lock, idleCheckInterval, [&] { return shutdown_ || status_.state == State::Arming; });
    }
    status_.state = State::Stopped;
} catch (...) {
    initializationFailed();
    throw;
}

void Controller::cycle(Camera &camera, const MakeDaq &makeDaq, const Json &applied) {
    // A process interruption after arming must leave the next melt inhibited.
    setInhibit(true);
    auto dir = reserve(root_);
    Json result = {{"run_id", dir.filename().string()},
                   {"started_unix_ms", nowMs()},
                   {"settings", settings_},
                   {"camera_applied", applied},
                   {"complete", false},
                   {"daq", nullptr},
                   {"camera", nullptr},
                   {"errors", Json::array()},
                   {"warnings", Json::array()}};
    persist(dir, result);
    {
        std::lock_guard lock(mutex_);
        status_.run = dir;
    }
    Json errors = Json::array();
    auto fail = [&](const char *operation, const std::string &detail) {
        std::lock_guard lock(mutex_);
        errors.push_back({{"operation", operation}, {"detail", detail}});
        const std::string_view step(operation);
        if (step.starts_with("camera."))
            cameraStatus_ = {DeviceConnection::Fault, detail};
        if (step.starts_with("daq.") && step != "daq.worker")
            daqStatus_ = {DeviceConnection::Fault, detail};
        // Publish Fault to the PLC immediately while the device workers finish cleanup.
        faulted_ = true;
        ending_ = true;
        changed_.notify_all();
    };
    bool armed = false;
    Json counts = nullptr;
    std::future<void> worker;
    std::unique_ptr<Daq> daq;
    const char *operation = "daq.create";
    try {
        daq = makeDaq(dir / "vi.bin");
        operation = "camera.arm";
        // Starting the DAQ also starts PFP1, so arm the camera before launching the DAQ worker.
        camera.arm(dir);
        armed = true;
        operation = "daq.worker";
        worker = std::async(std::launch::async, [&] {
            std::unique_lock lock(mutex_);
            if (ending_)
                return;
            // This commits the start. END arriving during the SDK call requests immediate stop.
            lock.unlock();
            const char *daqOperation = "daq.start";
            try {
                daq->start();
                daqOperation = "daq.acquire";
                lock.lock();
                daqStatus_ = {DeviceConnection::Acquiring, {}};
                if (!ending_) {
                    status_.state = State::Recording;
                    std::cout << "Recording " << dir << std::endl;
                }
                while (!ending_) {
                    changed_.wait_for(lock, 20ms, [&] { return ending_; });
                    lock.unlock();
                    daq->check();
                    const auto latest = daq->telemetry();
                    lock.lock();
                    if (latest && (!telemetry_ || latest->sequence != telemetry_->sequence))
                        telemetry_ = latest;
                }
                lock.unlock();
            } catch (const std::exception &e) {
                fail(daqOperation, e.what());
            }
            {
                std::lock_guard guard(mutex_);
                status_.state = State::Finalizing;
            }
            try {
                daq->stop();
                std::lock_guard guard(mutex_);
                if (daqStatus_.connection == DeviceConnection::Acquiring)
                    daqStatus_ = {DeviceConnection::LastCheckPassed, {}};
            } catch (const std::exception &e) {
                fail("daq.stop", e.what());
            }
            // stop() drains the final scans. This count is the camera's finalization reference.
            counts = daq->counts();
        });
        operation = "camera.capture";
        // The camera keeps draining frames while the DAQ worker stops and flushes the file.
        while (worker.wait_for(0ms) != std::future_status::ready) {
            try {
                camera.capture();
            } catch (...) {
                armed = false;
                throw;
            } // captureOne closes its recording on error.
        }
    } catch (const std::exception &e) {
        fail(operation, e.what());
    }
    if (worker.valid()) {
        try {
            worker.get();
        } catch (const std::exception &e) {
            fail("daq.worker", e.what());
        }
    }
    {
        std::lock_guard lock(mutex_);
        status_.state = State::Finalizing;
    }
    if (armed) {
        try {
            auto stats = camera.finish(counts.is_null() ? 0 : counts.at("scans").get<std::uint64_t>());
            stats["unpaired_trailing_frames"] = 0;
            if (!stats.at("matches_daq").get<bool>()) {
                constexpr std::uint64_t maxUnpairedTrailingFrames = 2;
                const auto expected = stats.at("expected_frames").get<std::uint64_t>();
                const auto received = stats.at("received_frames").get<std::uint64_t>();
                const auto saved = stats.at("saved_frames").get<std::uint64_t>();

                // Commissioning assumes a small surplus is at the tail. The clock
                // timing still needs verification, so retain the strict match result.
                if (!counts.is_null() && saved > expected &&
                    saved - expected <= maxUnpairedTrailingFrames && received == saved &&
                    stats.at("incomplete_frames") == 0 &&
                    stats.at("frame_id_discontinuities") == 0) {
                    const auto unpaired = saved - expected;
                    stats["unpaired_trailing_frames"] = unpaired;
                    result["warnings"].push_back({
                        {"operation", "camera.unpaired_trailing_frames"},
                        {"detail", std::to_string(unpaired) +
                            (unpaired == 1 ? " unpaired trailing frame" : " unpaired trailing frames")}
                    });
                } else {
                    fail("camera.integrity", "Frame count or continuity mismatch");
                }
            }
            result["camera"] = std::move(stats);
        } catch (const std::exception &e) {
            fail("camera.finish", e.what());
        }
    }
    result["daq"] = counts;
    if (!counts.is_null() && (counts.at("overruns") != 0 || counts.at("cache_overflows") != 0))
        fail("daq.integrity", "DAQ reported an overrun or cache overflow");
    std::unique_lock lock(mutex_);
    if (shutdown_)
        errors.push_back({{"operation", "shutdown"}, {"detail", "Operator shutdown during cycle"}});
    else if (counts.is_null() && errors.empty())
        errors.push_back({{"operation", "start.cancelled"}, {"detail", "END before DAQ start"}});
    result["ended_unix_ms"] = nowMs();
    result["errors"] = errors;
    result["complete"] = errors.empty();
    const bool fault = !errors.empty() && errors.front().at("operation") != "start.cancelled";
    faulted_ = fault;
    // Keep state readable during disk I/O. Check the hardware again before returning to Ready.
    lock.unlock();
    persist(dir, result);
    if (!fault)
        setInhibit(false);
    lock.lock();
    status_.lastResult = result;
    status_.state = fault ? State::Fault : State::Finalizing;
    preview_.reset();
    std::cout << dir << " complete=" << result["complete"] << " errors=" << errors.dump()
              << " warnings=" << result["warnings"].dump()
              << " state=" << name(status_.state) << std::endl;
}
} // namespace acquisition
