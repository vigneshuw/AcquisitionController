#include "Controller.hpp"
#include <chrono>
#include <fstream>
#include <future>
#include <iostream>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace acquisition {
using namespace std::chrono_literals;
namespace {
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
    }
    return "Unknown";
}
Controller::Controller(fs::path root, Json settings, bool plcMode, bool acknowledge)
    : acknowledge_(acknowledge), root_(std::move(root)), settings_(std::move(settings)) {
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

bool Controller::submit(Event event) {
    std::unique_lock lock(mutex_);
    if (shutdown_)
        return false;
    if (event == Event::Start) {
        if (status_.state != State::Ready)
            return false;
        status_.state = State::Arming;
        status_.run.clear();
        telemetry_.reset();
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
        return {State::Fault, std::nullopt};
    if (shutdown_ && (status_.state == State::Initializing || status_.state == State::Ready))
        return {State::Stopped, std::nullopt};
    return {status_.state, telemetry_};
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
    const bool inhibited = storageLock_ != -1 && fs::exists(inhibitPath());
    if (inhibited && !acknowledge_) {
        std::lock_guard lock(mutex_);
        status_.state = State::Fault;
        std::cerr << "Melt inhibited. Restart with --ack-fault after operator recovery." << std::endl;
        return;
    }
    const auto applied = camera.initialize();
    if (checkDaq)
        checkDaq();
    // Both hardware checks must succeed before acknowledging the persisted inhibit.
    if (inhibited)
        setInhibit(false);
    std::unique_lock lock(mutex_);
    status_.state = State::Ready;
    std::cout << (storageLock_ == -1 ? "Ready. Enter START or END." : "Ready for PLC commands.")
              << std::endl;
    while (true) {
        changed_.wait(lock, [&] { return shutdown_ || status_.state == State::Arming; });
        if (status_.state != State::Arming)
            break;
        lock.unlock();
        cycle(camera, makeDaq, applied);
        lock.lock();
        if (status_.state == State::Fault)
            return;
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
    if (!counts.is_null() && (counts.at("overruns") != 0 || counts.at("cache_overflows") != 0 ||
                              counts.at("partial_values_discarded") != 0))
        fail("daq.integrity", "Lost or discarded scan data");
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
    // Keep state readable during disk I/O and publish Ready only after finalization.
    lock.unlock();
    persist(dir, result);
    if (!fault)
        setInhibit(false);
    lock.lock();
    status_.lastResult = result;
    status_.state = fault ? State::Fault : State::Ready;
    std::cout << dir << " complete=" << result["complete"] << " errors=" << errors.dump()
              << " warnings=" << result["warnings"].dump()
              << " state=" << name(status_.state) << std::endl;
}
} // namespace acquisition
