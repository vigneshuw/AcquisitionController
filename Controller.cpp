#include "Controller.hpp"
#include <chrono>
#include <fstream>
#include <future>
#include <iostream>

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
Controller::Controller(fs::path root, Json settings)
    : root_(std::move(root)), settings_(std::move(settings)) {}

bool Controller::submit(Event event) {
    std::lock_guard lock(mutex_);
    if (shutdown_)
        return false;
    if (event == Event::Start) {
        if (status_.state != State::Ready)
            return false;
        status_.state = State::Arming;
        status_.run.clear();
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
void Controller::serve(Camera &camera, const MakeDaq &makeDaq) try {
    if (!fs::is_directory(root_))
        throw std::runtime_error("Recording root must exist: " + root_.string());
    const auto applied = camera.initialize();
    std::unique_lock lock(mutex_);
    status_.state = State::Ready;
    std::cout << "Ready. Enter START or END." << std::endl;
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
    std::lock_guard lock(mutex_);
    status_.state = State::Fault;
    throw;
}

void Controller::cycle(Camera &camera, const MakeDaq &makeDaq, const Json &applied) {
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
                    lock.lock();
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
            counts = daq->counts();
        });
        operation = "camera.capture";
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
    std::lock_guard lock(mutex_);
    if (shutdown_)
        errors.push_back({{"operation", "shutdown"}, {"detail", "Operator shutdown during cycle"}});
    else if (counts.is_null() && errors.empty())
        errors.push_back({{"operation", "start.cancelled"}, {"detail", "END before DAQ start"}});
    result["ended_unix_ms"] = nowMs();
    result["errors"] = errors;
    result["complete"] = errors.empty();
    persist(dir, result);
    status_.lastResult = result;
    const bool fault = !errors.empty() && errors.front().at("operation") != "start.cancelled";
    status_.state = fault ? State::Fault : State::Ready;
    std::cout << dir << " complete=" << result["complete"] << " errors=" << errors.dump()
              << " warnings=" << result["warnings"].dump()
              << " state=" << name(status_.state) << std::endl;
}
} // namespace acquisition
