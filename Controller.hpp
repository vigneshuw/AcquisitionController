#pragma once
#include <array>
#include <chrono>
#include <condition_variable>
#include <optional>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>

namespace acquisition {
using Json = nlohmann::json;
namespace fs = std::filesystem;

/**
 * @brief Camera operations owned by the controller's camera worker.
 */
struct Camera {
    virtual ~Camera() = default;
    /**
     * @brief Open the camera and apply its configuration before accepting a run.
     * @return Camera settings read back during initialization.
     */
    virtual Json initialize() = 0;

    /**
     * @brief Open the recording and arm the camera for DAQ clock pulses.
     * @param runDirectory Shared directory for the paired recording.
     */
    virtual void arm(const fs::path &runDirectory) = 0;

    /**
     * @brief Attempt to receive one frame within the camera's polling timeout.
     *
     * A timeout leaves the recording open. A capture failure closes the recording
     * before propagating the error.
     */
    virtual void capture() = 0;

    /**
     * @brief Drain frames still in transit, disarm, and finalize the recording.
     * @param scans Final count of complete multichannel scans after the DAQ stops.
     * @return Camera frame counts and continuity results.
     */
    virtual Json finish(std::uint64_t scans) = 0;
};
/**
 * @brief One complete 100 ms window of uncalibrated DAQ channel means.
 */
struct Telemetry {
    std::array<double, 8> means;                      ///< DAQ input volts in CH0–CH7 order.
    std::chrono::steady_clock::time_point receivedAt; ///< Monotonic timestamp for freshness checks.
    std::uint64_t sequence;                           ///< Window number within the acquisition.
};
/**
 * @brief DAQ operations for one paired recording.
 */
struct Daq {
    virtual ~Daq() = default;
    /** @brief Begin logging scans and start the PFP1 clock that triggers the camera. */
    virtual void start() = 0;

    /** @brief Check the running DAQ and throw if it has reported a failure. */
    virtual void check() = 0;

    /** @brief Stop acquisition and drain any remaining complete scans to disk. */
    virtual void stop() = 0;

    /**
     * @brief Read the DAQ recording counters after stop.
     * @return Complete scan and value counts, overruns, cache overflows, and discarded partial values.
     */
    virtual Json counts() const = 0;

    /**
     * @brief Read the latest complete V/I window for the current run.
     * @return A window if telemetry is enabled and one has completed, or an empty optional.
     */
    virtual std::optional<Telemetry> telemetry() const { return std::nullopt; }
};
/** @brief Create a fresh DAQ instance for the supplied binary output path. */
using MakeDaq = std::function<std::unique_ptr<Daq>(const fs::path &)>;
/** @brief Commands submitted by the PLC or the local console. */
enum class Event { Start, End, Shutdown };
/** @brief Lifecycle states of the paired acquisition. */
enum class State { Initializing, Ready, Arming, Recording, Finalizing, Fault, Stopped };
/** @brief Local status, including the latest finalized run manifest. */
struct Snapshot {
    State state = State::Initializing;
    fs::path run;               ///< Current or most recently assigned run directory.
    Json lastResult = nullptr;  ///< Null until a run is finalized.
};
/** @brief Acquisition state and V/I telemetry read together for a PLC reply. */
struct PlcSnapshot {
    State state;
    std::optional<Telemetry> telemetry;
};
/**
 * @brief Convert a lifecycle state to its console label.
 * @param state Acquisition lifecycle state.
 * @return Label with static lifetime.
 */
const char *name(State state);

/**
 * @brief Coordinate the camera and DAQ workers through one melt cycle at a time.
 */
class Controller {
  public:
    /**
     * @brief Configure cycle control and reserve the recording root in PLC mode.
     * @param root Existing directory that will contain the run directories.
     * @param settings Configuration saved in each run manifest.
     * @param plcMode Enable the recording-root lock and persistent melt inhibit.
     * @param acknowledge Allow an existing inhibit to clear after hardware initialization succeeds.
     */
    Controller(fs::path root, Json settings, bool plcMode = false, bool acknowledge = false);

    /** @brief Release the PLC recording-root lock after the workers have stopped. */
    ~Controller();

    /**
     * @brief Submit an event from any thread.
     * @param event Requested start, end, or shutdown.
     * @return True if accepted. An inapplicable event leaves the current cycle intact.
     */
    bool submit(Event event);

    /**
     * @brief Read local status under the controller lock.
     * @return Current state, run path, and latest finalized result.
     */
    Snapshot snapshot() const;

    /**
     * @brief Read the PLC view under the controller lock.
     * @return State and latest V/I window. A fault takes precedence during cleanup.
     */
    PlcSnapshot plcSnapshot() const;

    /** @brief Publish a startup failure and persist the melt inhibit in PLC mode. */
    void initializationFailed();

    /**
     * @brief Run the acquisition loop on the camera-owning thread.
     *
     * Blocks until shutdown or a cycle fault. Other threads may submit events
     * and read status while the acquisition loop is running.
     *
     * @param camera Camera adapter owned by the calling thread.
     * @param makeDaq Factory for the fresh DAQ instance used by each run.
     * @param checkDaq Optional idle hardware check before declaring Ready.
     */
    void serve(Camera &camera, const MakeDaq &makeDaq, const std::function<void()> &checkDaq = {});

  private:
    /**
     * @brief Run a single accepted cycle and persist its final result.
     * @param camera Initialized camera on its owning thread.
     * @param makeDaq Factory for a DAQ bound to the new run's output file.
     * @param applied Settings read back from the camera at startup.
     */
    void cycle(Camera &camera, const MakeDaq &makeDaq, const Json &applied);

    /**
     * @brief Update the durable melt-inhibit marker when PLC mode is enabled.
     * @param active True to create or retain the marker, false to remove it.
     */
    void setInhibit(bool active);

    /** @return Path to the inhibit marker in the recording root. */
    fs::path inhibitPath() const;
    int storageLock_ = -1;
    bool acknowledge_;
    bool faulted_ = false;
    std::optional<Telemetry> telemetry_;
    fs::path root_;
    Json settings_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    Snapshot status_;
    bool ending_ = false;
    bool shutdown_ = false;
};
} // namespace acquisition
