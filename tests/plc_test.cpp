#include "PlcServer.hpp"
#include "scan_averages.h"
#include <atomic>
#include <cerrno>
#include <future>
#include <iostream>
#include <modbus.h>
#include <thread>

using namespace acquisition;
using namespace std::chrono_literals;

namespace {
void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(std::string(message) + " (errno " + std::to_string(errno) + ")");
}
template <class Predicate> void await(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready()) {
        require(std::chrono::steady_clock::now() < deadline, "Timed out waiting for state");
        std::this_thread::sleep_for(2ms);
    }
}

void averages() {
    DaqScanAverages collector;
    collector.reset(8, 1000);
    std::vector<double> scans;
    for (int scan = 0; scan < 2000; ++scan)
        for (int ch = 0; ch < 8; ++ch)
            scans.push_back(ch + (scan < 1000 ? (scan % 2) * 2.0 : 9.0));
    auto samples = std::span<const double>(scans);
    collector.append(samples.first(312 * 8));
    collector.append(samples.subspan(312 * 8, 687 * 8));
    require(!collector.latest(), "Published an incomplete window");
    collector.append(samples.subspan(999 * 8, 19 * 8));
    auto first = collector.latest();
    require(first->sequence == 1 && first->channels[7] == 8.0, "Wrong first window");
    collector.append(samples.subspan(1018 * 8));
    auto second = collector.latest();
    require(second->sequence == 2 && second->channels[0] == 9.0, "Wrong second window");
    collector.reset(8, 1000);
    require(!collector.latest(), "A new session inherited a window");
}

struct Controls {
    std::atomic_bool fail{false};
    std::atomic_bool holdArm{false};
    std::atomic_bool holdStop{false};
    std::atomic_bool inArm{false};
    std::atomic_bool inStop{false};
    std::atomic_int starts{0};
    std::atomic_bool cameraOnline{true}, daqOnline{true};
    std::atomic_int cameraOpens{0};
};
class FakeCamera : public Camera {
    Controls &controls_;

  public:
    explicit FakeCamera(Controls &controls) : controls_(controls) {}
    Json initialize() override {
        checkIdle();
        ++controls_.cameraOpens;
        return Json::object();
    }
    void checkIdle() override {
        if (!controls_.cameraOnline)
            throw DeviceUnavailable("Camera is offline");
    }
    void arm(const fs::path &) override {
        controls_.inArm = true;
        await([this] { return !controls_.holdArm; });
    }
    void capture() override {
        checkIdle();
        std::this_thread::sleep_for(2ms);
    }
    Json finish(std::uint64_t count) override {
        return {{"matches_daq", true}, {"expected_frames", count}};
    }
};
class FakeDaq : public Daq {
    Controls &controls_;

  public:
    explicit FakeDaq(Controls &controls) : controls_(controls) {}
    void start() override { ++controls_.starts; }
    void stop() override {
        controls_.inStop = true;
        await([this] { return !controls_.holdStop; });
    }
    void check() override {
        if (controls_.fail || !controls_.daqOnline)
            throw DeviceUnavailable("DAQ is offline");
    }
    std::optional<Telemetry> telemetry() const override {
        return Telemetry{{1.25, -0.1256, 0, 1, 2.5, 9, 3, 4}, std::chrono::steady_clock::now(), 1};
    }
    Json counts() const override {
        return {
            {"scans", 1000}, {"overruns", 0}, {"cache_overflows", 0}, {"partial_values_discarded", 0}};
    }
};
struct Client {
    std::unique_ptr<modbus_t, decltype(&modbus_free)> context;
    explicit Client(int port) : context(modbus_new_tcp("127.0.0.1", port), modbus_free) {
        require(context && modbus_set_slave(context.get(), 1) == 0, "Client setup failed");
        require(modbus_connect(context.get()) == 0, "Client connect failed");
    }
    ~Client() { modbus_close(context.get()); }
    int write(int value) { return modbus_write_register(context.get(), 0, value); }
    std::array<std::uint16_t, 10> read() {
        std::array<std::uint16_t, 10> out{};
        require(modbus_read_input_registers(context.get(), 0, out.size(), out.data()) == 10,
                "FC04 input read failed");
        return out;
    }
};

void exercise(const fs::path &root, const PlcSettings &settings, bool acknowledge, bool firstRun,
              bool failRecovery = false) {
    Controls controls;
    Controller controller(root, Json::object(), true, acknowledge);
    PlcServer server(controller, settings);
    std::jthread network([&](std::stop_token stop) { server.serve(stop); });
    auto worker = std::async(std::launch::async, [&] {
        FakeCamera camera(controls);
        controller.serve(
            camera, [&](const fs::path &) { return std::make_unique<FakeDaq>(controls); },
            [&] {
                if (failRecovery)
                    throw std::runtime_error("DAQ initialization failure");
            });
    });
    try {
        auto client = std::make_unique<Client>(server.port());
        if ((!firstRun && !acknowledge) || failRecovery) {
            await([&] { return client->read()[8] == 5; });
            require(client->read()[9] == 0 && client->write(0) == 1 && client->write(1) == -1,
                    "Restart bypassed the fault latch");
        } else {
            await([&] { return client->read()[8] == 1; });
            require(client->read()[9] == 0 && client->write(1) == -1, "START accepted before zero");
            require(client->write(0) == 1 && client->read()[9] == 1, "Zero handshake failed");
            require(client->write(7) == -1 && errno == EMBXILVAL, "Invalid value accepted");
            std::uint16_t alternateValue = 1;
            require(modbus_write_registers(client->context.get(), 0, 1, &alternateValue) == -1 &&
                        errno == EMBXILFUN,
                    "FC16 bypassed command validation");
            require(modbus_set_slave(client->context.get(), 2) == 0 && client->write(1) == -1 &&
                        errno == EMBXGTAR && modbus_set_slave(client->context.get(), 1) == 0,
                    "Incorrect Modbus Unit ID accepted");
            controls.holdArm = true;
            require(client->write(1) == 1 && client->write(1) == 1,
                    "Duplicate START changed command state");
            await([&] { return controls.inArm.load(); });
            require(client->read()[8] == 2 && client->read()[9] == 0, "Arming status mismatch");
            require(client->write(0) == 1 && client->write(0) == 1, "STOP during arming failed");
            controls.holdArm = false;
            await([&] { return client->read()[9] == 1; });
            require(controls.starts == 0, "Cancelled arming started DAQ");

            require(client->write(1) == 1, "START rejected after cancellation");
            await([&] { return client->read()[0] == 1000; });
            auto values = client->read();
            require(values[1] == static_cast<std::uint16_t>(-100) && values[2] == 0 &&
                        values[4] == 18750 && values[5] == 0x8000 && values[7] == 30000 &&
                        values[8] == 3 && values[9] == 0,
                    "Telemetry scaling, order or status mismatch");
            client.reset();
            client = std::make_unique<Client>(server.port());
            require(client->write(1) == 1 && controls.starts == 1 && client->read()[8] == 3,
                    "Reconnect replay started another run");
            await([&] { return client->read()[0] == 0x8000; });
            require(client->write(0) == 1, "Reconnected STOP failed");
            await([&] { return client->read()[9] == 1; });
            require(!fs::exists(root / ".melt-inhibit"), "Clean END retained the inhibit");
            if (firstRun) {
                controls.inStop = false;
                require(client->write(1) == 1, "Second START failed");
                await([&] { return client->read()[8] == 3; });
                controls.holdStop = true;
                controls.fail = true;
                await([&] { return controls.inStop.load(); });
                require(client->read()[8] == 5 && client->read()[9] == 0,
                        "Fault was hidden during cleanup");
                require(client->write(1) == -1, "START acknowledged during fault");
                controls.holdStop = false;
                await([&] { return worker.wait_for(0ms) == std::future_status::ready; });
                require(client->read()[8] == 5 && fs::exists(root / ".melt-inhibit"),
                        "Fault was not served and persisted after cleanup");
            }
        }
    } catch (...) {
        controls.holdArm = false;
        controls.holdStop = false;
        controller.submit(Event::Shutdown);
        throw;
    }
    controller.submit(Event::Shutdown);
    if (failRecovery) {
        bool failed = false;
        try {
            worker.get();
        } catch (const std::runtime_error &e) {
            failed = std::string_view(e.what()) == "DAQ initialization failure";
        }
        require(failed && fs::exists(root / ".melt-inhibit"), "Failed recovery cleared the inhibit");
    } else {
        worker.get();
    }
}

void idleReconnect(const fs::path &root, const PlcSettings &settings) {
    require(fs::create_directory(root), "Cannot create reconnect test directory");
    Controls controls;
    controls.cameraOnline = false;
    controls.daqOnline = false;
    std::atomic_bool pauseDaqCheck{false}, daqCheckPaused{false};
    Controller controller(root, {{"manual_ops_ui", Json::object()},
                                 {"modbus", {{"handshake", "operator_approval_v1"}}}}, true);
    const Json details = {{"composition", "Nb100"}, {"total_mass_g", 10}, {"melt_count", 1},
                          {"operator_name", "Reconnect test"}};
    PlcServer server(controller, settings);
    std::jthread network([&](std::stop_token stop) { server.serve(stop); });
    auto worker = std::async(std::launch::async, [&] {
        FakeCamera camera(controls);
        controller.serve(
            camera, [&](const fs::path &) { return std::make_unique<FakeDaq>(controls); },
            [&] {
                if (pauseDaqCheck) {
                    daqCheckPaused = true;
                    await([&] { return !pauseDaqCheck; });
                }
                if (!controls.daqOnline)
                    throw DeviceUnavailable("DAQ is offline");
            });
    });
    try {
        Client client(server.port());
        auto waitForDevices = [&](DeviceConnection camera, DeviceConnection daq) {
            await([&] {
                const auto status = controller.operatorSnapshot();
                return status.state == State::WaitingForDevices &&
                       status.camera.connection == camera && status.daq.connection == daq;
            });
            const auto registers = client.read();
            require(registers[8] == 7 && registers[9] == 0, "Outage did not inhibit clearance");
            require(client.write(0) == 1 && client.write(1) == -1, "START accepted with a device offline");
            require(!fs::exists(root / ".melt-inhibit"), "Idle outage created a fault latch");
        };
        auto expectFreshHandshake = [&] {
            await([&] { return client.read()[8] == 1; });
            require(client.read()[9] == 0 && client.write(1) == -1,
                    "Recovered controller reused the pre-outage handshake");
            require(client.write(0) == 1 && client.read()[9] == 0, "Recovered zero handshake failed");
            require(controls.starts == 0, "Reconnect started acquisition on its own");
        };
        waitForDevices(DeviceConnection::Offline, DeviceConnection::Offline);
        controls.cameraOnline = true;
        waitForDevices(DeviceConnection::Connected, DeviceConnection::Offline);
        controls.daqOnline = true;
        expectFreshHandshake();
        require(controls.cameraOpens == 1, "DAQ recovery unnecessarily reopened the camera");

        controls.cameraOnline = false;
        waitForDevices(DeviceConnection::Offline, DeviceConnection::LastCheckPassed);
        controls.cameraOnline = true;
        expectFreshHandshake();
        require(controls.cameraOpens == 2, "Camera recovery did not reopen the camera");

        // Catch a START racing a health check that has not detected the outage yet.
        pauseDaqCheck = true;
        await([&] { return daqCheckPaused.load(); });
        controls.daqOnline = false;
        require(client.write(1) == 1, "Racing START could not be exercised");
        const auto staleRequest = controller.operatorSnapshot().requestId;
        require(!staleRequest.empty() && client.read()[8] == 8, "Missing operator request");
        pauseDaqCheck = false;
        waitForDevices(DeviceConnection::Connected, DeviceConnection::Offline);
        require(controller.snapshot().run.empty(), "A failed equipment check reserved a run directory");
        controls.daqOnline = true;
        expectFreshHandshake();
        require(controls.cameraOpens == 2, "Idle DAQ loss closed the camera session");

        require(client.write(1) == 1, "Fresh START rejected after reconnect");
        require(!controller.approve(staleRequest, details), "Recovered controller reused stale approval");
        require(controller.approve(controller.operatorSnapshot().requestId, details),
                "Operator submission after reconnect rejected");
        await([&] { return client.read()[8] == 3; });
        require(client.read()[9] == 1, "Approved recording missing clearance");
        controls.cameraOnline = false;
        await([&] { return worker.wait_for(0ms) == std::future_status::ready; });
        controls.cameraOnline = true;
        const auto run = controller.snapshot();
        require(run.lastResult.at("complete") == false && fs::exists(root / ".melt-inhibit"),
                "Camera loss during recording did not preserve the incomplete run and inhibit");
        require(client.read()[8] == 5 && client.read()[9] == 0 && client.write(1) == -1 &&
                    controller.operatorSnapshot().camera.connection == DeviceConnection::Fault,
                "Restoring an active-run camera fault bypassed operator recovery");
    } catch (...) {
        pauseDaqCheck = false;
        controller.submit(Event::Shutdown);
        throw;
    }
    controller.submit(Event::Shutdown);
    worker.get();
}
} // namespace

int main(int argc, char **argv) {
    char directory[] = "/tmp/acquisition-plc-XXXXXX";
    if (argc != 2 || !mkdtemp(directory))
        return 1;
    try {
        averages();
        auto settings = loadPlcSettings(
            {{"bind_address", "127.0.0.1"}, {"port", 1502}, {"unit_id", 1}, {"calibration", argv[1]}});
        settings.port = 0; // Let the kernel reserve a free loopback port.
        exercise(directory, settings, false, true);
        exercise(directory, settings, false, false);
        exercise(directory, settings, true, false, true);
        exercise(directory, settings, true, false);
        idleReconnect(fs::path(directory) / "idle-reconnect", settings);
        fs::remove_all(directory);
        return 0;
    } catch (const std::exception &e) {
        std::cerr << directory << ": " << e.what() << '\n';
        return 1;
    }
}
