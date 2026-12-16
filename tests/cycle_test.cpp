#include "Controller.hpp"
#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <iostream>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace acquisition;
using namespace std::chrono_literals;
namespace {
void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}
template <class Condition> void await(Condition condition) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!condition()) {
        require(std::chrono::steady_clock::now() < deadline,
                "Timed out waiting for lifecycle transition");
        std::this_thread::sleep_for(1ms);
    }
}
enum class Scenario {
    Normal,
    ArmFailure,
    CancelArming,
    StartFailure,
    CaptureFailure,
    DaqFault,
    Mismatch,
    OneTrailingFrame,
    TwoTrailingFrames,
    ExcessFrames,
    SurplusWithGap,
    SurplusWithIncompleteFrame,
    SurplusWithUnsavedFrame,
    SurplusWithPartialDaqScan,
    DaqOverrun,
    DaqCacheOverflow,
    Shutdown
};
struct Probe {
    Scenario scenario;
    std::atomic_bool arming{false}, armed{false}, releaseArm{false}, stopping{false},
        capturedDuringStop{false};
    std::atomic_int starts{0}, stops{0}, captures{0}, finishes{0};
};
class TestCamera final : public Camera {
    Probe &p_;
    std::thread::id owner_;
    void checkOwner() { require(owner_ == std::this_thread::get_id(), "Camera changed threads"); }

  public:
    explicit TestCamera(Probe &p) : p_(p) {}
    Json initialize() override {
        owner_ = std::this_thread::get_id();
        return {{"width", 128}};
    }
    void arm(const fs::path &dir) override {
        checkOwner();
        p_.arming = true;
        if (p_.scenario == Scenario::ArmFailure)
            throw std::runtime_error("Injected arming error");
        if (p_.scenario == Scenario::CancelArming)
            await([&] { return p_.releaseArm.load(); });
        require(fs::create_directory(dir / "camera"), "Reused camera directory");
        p_.armed = true;
    }
    void capture() override {
        checkOwner();
        if (p_.scenario == Scenario::CaptureFailure && p_.starts > 0)
            throw std::runtime_error("Injected camera failure");
        ++p_.captures;
        if (p_.stopping)
            p_.capturedDuringStop = true;
        std::this_thread::sleep_for(1ms);
    }
    Json finish(std::uint64_t scans) override {
        checkOwner();
        require(scans == (p_.starts > 0 ? 253U : 0U), "Wrong final scan count");
        ++p_.finishes;
        p_.armed = false;
        const auto expected = scans / 100;
        auto saved = expected;
        unsigned gaps = 0, incomplete = 0, unsaved = 0;
        switch (p_.scenario) {
        case Scenario::Mismatch: --saved; break;
        case Scenario::OneTrailingFrame:
        case Scenario::SurplusWithPartialDaqScan: ++saved; break;
        case Scenario::TwoTrailingFrames: saved += 2; break;
        case Scenario::ExcessFrames: saved += 3; break;
        case Scenario::SurplusWithGap: ++saved; gaps = 1; break;
        case Scenario::SurplusWithIncompleteFrame: ++saved; incomplete = 1; break;
        case Scenario::SurplusWithUnsavedFrame: ++saved; unsaved = 1; break;
        default: break;
        }
        return {{"expected_frames", expected}, {"saved_frames", saved},
                {"received_frames", saved + unsaved}, {"incomplete_frames", incomplete},
                {"frame_id_discontinuities", gaps},
                {"matches_daq", saved == expected && !gaps && !incomplete && !unsaved}};
    }
};
class TestDaq final : public Daq {
    Probe &p_;
    fs::path path_;

  public:
    TestDaq(Probe &p, fs::path path) : p_(p), path_(std::move(path)) {}
    void start() override {
        require(p_.armed, "DAQ started before camera armed");
        ++p_.starts;
        if (p_.scenario == Scenario::StartFailure)
            throw std::runtime_error("Injected start error");
        std::ofstream(path_).put('x');
    }
    void check() override {
        if (p_.scenario == Scenario::DaqFault)
            throw std::runtime_error("Injected DAQ fault");
    }
    void stop() override {
        ++p_.stops;
        p_.stopping = true;
        if (p_.scenario != Scenario::CaptureFailure)
            await([&] { return p_.capturedDuringStop.load(); });
        p_.stopping = false;
    }
    Json counts() const override {
        return {
            {"scans", 253},
            {"overruns", p_.scenario == Scenario::DaqOverrun ? 1 : 0},
            {"cache_overflows", p_.scenario == Scenario::DaqCacheOverflow ? 1 : 0},
            {"partial_values_discarded", p_.scenario == Scenario::SurplusWithPartialDaqScan ? 4 : 0}};
    }
};
void exercise(Scenario scenario, const fs::path &root) {
    Probe p{scenario};
    Controller c(root, Json::object());
    auto worker = std::async(std::launch::async, [&] {
        TestCamera camera(p);
        c.serve(camera, [&](const fs::path &path) { return std::make_unique<TestDaq>(p, path); });
    });
    try {
        await([&] { return c.snapshot().state == State::Ready; });
        fs::path previous;
        const int runs = scenario == Scenario::Normal ? 2 : 1;
        for (int run = 1; run <= runs; ++run) {
            p.capturedDuringStop = false;
            require(c.submit(Event::Start), "START rejected");
            require(!c.submit(Event::Start), "Duplicate START accepted");
            if (scenario == Scenario::CancelArming) {
                await([&] { return p.arming.load(); });
                require(c.submit(Event::End), "END rejected while arming");
                p.releaseArm = true;
            } else if (scenario != Scenario::ArmFailure && scenario != Scenario::StartFailure &&
                       scenario != Scenario::CaptureFailure && scenario != Scenario::DaqFault) {
                await([&] { return c.snapshot().state == State::Recording; });
                if (scenario == Scenario::Shutdown)
                    c.submit(Event::Shutdown);
                else {
                    require(c.submit(Event::End), "END rejected");
                    require(!c.submit(Event::End), "Duplicate END accepted");
                }
            }
            await([&] {
                auto s = c.snapshot();
                return (s.state == State::Ready || s.state == State::Fault) && s.run != previous;
            });
            const auto s = c.snapshot();
            const auto operatorStatus = c.operatorSnapshot();
            if (scenario == Scenario::CaptureFailure)
                require(operatorStatus.camera.connection == DeviceConnection::Fault &&
                        operatorStatus.camera.error == "Injected camera failure",
                        "Camera failure missing from operator status");
            if (scenario == Scenario::DaqFault)
                require(operatorStatus.daq.connection == DeviceConnection::Fault &&
                        operatorStatus.daq.error == "Injected DAQ fault",
                        "DAQ failure missing from operator status");
            require(!s.run.empty(), "Missing run path");
            auto result = Json::parse(std::ifstream(s.run / "run.json"));
            require(result == s.lastResult, "Snapshot and persisted result differ");
            const bool acceptedSurplus = scenario == Scenario::OneTrailingFrame ||
                                         scenario == Scenario::TwoTrailingFrames ||
                                         scenario == Scenario::SurplusWithPartialDaqScan;
            require(result.at("complete") == (scenario == Scenario::Normal || acceptedSurplus),
                    "Unexpected run outcome");
            require(result.at("warnings").size() == (acceptedSurplus ? 1u : 0u),
                    "Unexpected trailing-frame warning count");
            if (acceptedSurplus)
                require(s.state == State::Ready && result["errors"].empty(),
                        "Accepted surplus should allow another run");
            if (scenario == Scenario::Mismatch || scenario == Scenario::ExcessFrames ||
                scenario == Scenario::SurplusWithGap || scenario == Scenario::SurplusWithIncompleteFrame ||
                scenario == Scenario::SurplusWithUnsavedFrame)
                require(s.state == State::Fault && result["errors"].size() == 1 &&
                            result["errors"][0]["operation"] == "camera.integrity",
                        "Invalid camera capture should remain a camera integrity fault");
            if (acceptedSurplus) {
                const int unpaired = scenario == Scenario::TwoTrailingFrames ? 2 : 1;
                require(result["camera"]["unpaired_trailing_frames"] == unpaired &&
                            result["camera"]["matches_daq"] == false &&
                            result["warnings"][0]["operation"] == "camera.unpaired_trailing_frames",
                        "Trailing-frame count or strict synchronization result is wrong");
            }
            if (scenario == Scenario::SurplusWithPartialDaqScan)
                require(result.at("daq").at("partial_values_discarded") == 4,
                        "Manifest lost the partial final scan count");
            if (scenario == Scenario::DaqOverrun || scenario == Scenario::DaqCacheOverflow)
                require(s.state == State::Fault && result["errors"].size() == 1 &&
                            result["errors"][0]["operation"] == "daq.integrity",
                        "DAQ buffer loss should latch an integrity fault");
            const int expectedStarts =
                (scenario == Scenario::CancelArming || scenario == Scenario::ArmFailure) ? 0 : run;
            require(p.starts == expectedStarts && p.stops == expectedStarts,
                    "Incorrect number of starts/stops");
            const bool closed = scenario == Scenario::ArmFailure || scenario == Scenario::CaptureFailure;
            require(p.finishes == (closed ? 0 : run), "Incorrect camera finalization count");
            if (scenario == Scenario::Normal)
                require(fs::is_regular_file(s.run / "vi.bin") &&
                            result["camera"]["expected_frames"] == 2,
                        "Missing paired recording");
            previous = s.run;
        }
    } catch (...) {
        p.releaseArm = true;
        c.submit(Event::Shutdown);
        throw;
    }
    c.submit(Event::Shutdown);
    worker.get();
}

void exercisePreview(const fs::path &root) {
    Probe p{Scenario::Normal};
    Controller c(root, {{"manual_ops_ui", Json::object()}});
    auto worker = std::async(std::launch::async, [&] {
        TestCamera camera(p);
        c.serve(camera, [&](const fs::path &path) { return std::make_unique<TestDaq>(p, path); }, [] {});
    });
    try {
        await([&] { return c.snapshot().state == State::Ready; });
        auto status = c.operatorSnapshot();
        require(status.camera.connection == DeviceConnection::Connected &&
                status.daq.connection == DeviceConnection::LastCheckPassed,
                "Idle device status misleading");
        const std::array<std::uint8_t, 4> mono8{0, 128, 192, 255};
        const std::array<std::uint8_t, 8> mono12{0, 0, 0, 8, 0, 12, 255, 15};
        c.offerPreview(mono8, 2, 2);
        require(!c.previewFrame(), "Idle camera frame was published");
        require(c.submit(Event::Start), "Preview cycle start rejected");
        await([&] { return c.operatorSnapshot().state == State::Recording; });
        status = c.operatorSnapshot();
        require(status.daq.connection == DeviceConnection::Acquiring && !status.runId.empty(),
                "Active run missing from operator status");
        std::shared_ptr<const PreviewFrame> first;
        await([&] {
            c.offerPreview(mono8, 2, 2);
            return static_cast<bool>(first = c.previewFrame());
        });
        require(first->runId == status.runId && first->width == 2 && first->height == 2 &&
                static_cast<unsigned char>(first->pixels[1]) == 128, "Mono8 preview invalid");
        std::shared_ptr<const PreviewFrame> second;
        await([&] {
            c.offerPreview(mono12, 2, 2, true);
            second = c.previewFrame();
            return second && second->sequence != first->sequence;
        });
        require(second->publishedAt - first->publishedAt >= 33'333'334ns,
                "Preview exceeded 30 fps");
        require(first->pixels == second->pixels, "Mono12 conversion invalid");
        await([&] { return !c.previewFrame(); });

        const std::vector<std::uint8_t> fullSize(1440 * 1080, 127);
        std::shared_ptr<const PreviewFrame> resized;
        await([&] {
            c.offerPreview(fullSize, 1440, 1080);
            return static_cast<bool>(resized = c.previewFrame());
        });
        require(resized->width == 960 && resized->height == 720 &&
                resized->pixels.size() == 960 * 720 &&
                static_cast<unsigned char>(resized->pixels.back()) == 127,
                "Preview did not preserve aspect or pixel data while resizing");
        require(c.submit(Event::End) && !c.previewFrame(), "Frame visible after END");
        await([&] { return c.operatorSnapshot().state == State::Ready; });
        require(c.operatorSnapshot().runId.empty(), "Finalized run shown as active");
        require(c.submit(Event::Start), "Second preview cycle start rejected");
        await([&] { return c.operatorSnapshot().state == State::Recording; });
        require(c.operatorSnapshot().runId != first->runId && !c.previewFrame(),
                "Old frame leaked into new recording");
        require(c.submit(Event::End), "Second preview cycle end rejected");
        await([&] { return c.operatorSnapshot().state == State::Ready; });
    } catch (...) {
        c.submit(Event::Shutdown);
        throw;
    }
    c.submit(Event::Shutdown);
    worker.get();
}
void exerciseSlowDaqCheck(const fs::path &root) {
    Controller c(root, {{"manual_ops_ui", Json::object()},
                        {"modbus", {{"handshake", "operator_approval_v1"}}},
                        {"daq_only_commissioning", true}}, true);
    std::atomic_int checks{0};
    auto worker = std::async(std::launch::async, [&] {
        c.serve(nullptr, [](const fs::path &) -> std::unique_ptr<Daq> {
            throw std::logic_error("Pending request started acquisition");
        }, [&] {
            std::this_thread::sleep_for(checks == 1 ? 5100ms : 100ms);
            ++checks;
        });
    });
    try {
        await([&] { return c.plcSnapshot().state == State::Ready; });
        const auto generation = c.plcSnapshot().deviceGeneration;
        require(c.submit(Event::Start, generation), "START rejected on ready DAQ");
        const auto request = c.operatorSnapshot().requestId;
        const auto deadline = std::chrono::steady_clock::now() + 7500ms;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto plc = c.plcSnapshot();
            require(plc.state == State::WaitingForOperator && plc.deviceGeneration == generation &&
                        c.operatorSnapshot().requestId == request,
                    "Slow successful idle probe invalidated a pending request");
            std::this_thread::sleep_for(10ms);
        }
        require(checks >= 2, "Slow idle probe did not repeat");
    } catch (...) {
        c.submit(Event::Shutdown);
        throw;
    }
    c.submit(Event::Shutdown);
    worker.get();
}
} // namespace
int main() {
    char path[] = "/tmp/case2-tests-XXXXXX";
    if (!mkdtemp(path))
        return 1;
    try {
        for (auto scenario :
             {Scenario::Normal, Scenario::ArmFailure, Scenario::CancelArming, Scenario::StartFailure,
              Scenario::CaptureFailure, Scenario::DaqFault, Scenario::Mismatch, Scenario::OneTrailingFrame,
              Scenario::TwoTrailingFrames, Scenario::ExcessFrames, Scenario::SurplusWithGap,
              Scenario::SurplusWithIncompleteFrame, Scenario::SurplusWithUnsavedFrame,
              Scenario::SurplusWithPartialDaqScan, Scenario::DaqOverrun, Scenario::DaqCacheOverflow,
              Scenario::Shutdown})
            exercise(scenario, path);
        exercisePreview(path);
        exerciseSlowDaqCheck(path);
        fs::remove_all(path);
        return 0;
    } catch (const std::exception &e) {
        std::cerr << path << ": " << e.what() << '\n';
        return 1;
    }
}
