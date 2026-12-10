#pragma once
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>

namespace acquisition {
using Json = nlohmann::json;
namespace fs = std::filesystem;

struct Camera {
    virtual ~Camera() = default;
    virtual Json initialize() = 0;
    virtual void arm(const fs::path &) = 0;
    virtual void capture() = 0;
    virtual Json finish(std::uint64_t scans) = 0;
};
struct Daq {
    virtual ~Daq() = default;
    virtual void start() = 0;
    virtual void check() = 0;
    virtual void stop() = 0;
    virtual Json counts() const = 0;
};
using MakeDaq = std::function<std::unique_ptr<Daq>(const fs::path &)>;
enum class Event { Start, End, Shutdown };
enum class State { Initializing, Ready, Arming, Recording, Finalizing, Fault, Stopped };
struct Snapshot {
    State state = State::Initializing;
    fs::path run;
    Json lastResult = nullptr;
};
const char *name(State state);

class Controller {
  public:
    Controller(fs::path root, Json settings);
    bool submit(Event);
    Snapshot snapshot() const;
    // Call on the camera-owning thread. Events may arrive from any thread.
    void serve(Camera &, const MakeDaq &);

  private:
    void cycle(Camera &, const MakeDaq &, const Json &applied);
    fs::path root_;
    Json settings_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    Snapshot status_;
    bool ending_ = false;
    bool shutdown_ = false;
};
} // namespace acquisition
