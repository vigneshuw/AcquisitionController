/** @file PlcServer.cpp
 *  @brief Modbus TCP request handling, PLC handshake, and measurement encoding.
 */
#include "PlcServer.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cmath>
#include <fstream>
#include <modbus.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace acquisition {
namespace {
// Reserve the lowest signed INT16 value for missing, stale, or out-of-range telemetry.
constexpr std::uint16_t unavailable = 0x8000;
constexpr int holdingCount = 1;
constexpr int inputCount = 10;
constexpr int tcpHeaderLength = 7;
constexpr int fixedRequestLength = 12;

std::system_error socketError(const char *operation) {
    return {errno, std::generic_category(), operation};
}
int setting(const Json &config, const char *key, int low, int high) {
    const auto &value = config.at(key);
    if (!value.is_number_integer() || value < low || value > high)
        throw std::invalid_argument(std::string("Invalid Modbus ") + key);
    return value.get<int>();
}
std::uint16_t word(const std::uint8_t *p) { return (static_cast<std::uint16_t>(p[0]) << 8) | p[1]; }
// These wire values form the PLC contract and are independent of enum ordering.
std::uint16_t stateCode(State state) {
    switch (state) {
    case State::Initializing:
        return 0;
    case State::Ready:
        return 1;
    case State::Arming:
        return 2;
    case State::Recording:
        return 3;
    case State::Finalizing:
        return 4;
    case State::Fault:
        return 5;
    case State::Stopped:
        return 6;
    case State::WaitingForOperator:
        return 8;
    case State::WaitingForDevices:
        return 7;
    }
    return 5;
}
} // namespace

PlcSettings loadPlcSettings(const Json &config) {
    PlcSettings settings{config.at("bind_address").get<std::string>(),
                         setting(config, "port", 1, 65535),
                         setting(config, "unit_id", 1, 247),
                         {}};
    in_addr ip{};
    if (::inet_pton(AF_INET, settings.bindAddress.c_str(), &ip) != 1)
        throw std::invalid_argument("Modbus bind_address must be an IPv4 address");
    std::ifstream input(config.at("calibration").get<std::string>());
    if (!input)
        throw std::runtime_error("Cannot open Modbus V/I calibration");
    const auto electrodes = Json::parse(input).at("electrodes");
    if (!electrodes.is_array() || electrodes.size() != 4)
        throw std::invalid_argument("V/I calibration requires four electrodes");
    std::array<bool, 4> seen{};
    for (const auto &row : electrodes) {
        const int electrode = setting(row, "number", 1, 4) - 1;
        if (seen[electrode])
            throw std::invalid_argument("Duplicate calibration electrode");
        seen[electrode] = true;
        for (bool current : {false, true}) {
            const int channel = electrode + (current ? 4 : 0);
            const char *kind = current ? "current" : "voltage";
            const char *channelKey = current ? "current_channel" : "voltage_channel";
            if (setting(row, channelKey, 0, 7) != channel)
                throw std::invalid_argument("V/I calibration channel mapping differs from CH0–CH7");
            const auto &calibration = row.at(kind);
            const double scale = calibration.at("scale").get<double>();
            const double offset = calibration.at("offset").get<double>();
            if (!std::isfinite(scale) || scale == 0 || !std::isfinite(offset))
                throw std::invalid_argument("Invalid V/I scale or offset");
            settings.calibration[channel] = {scale, offset};
        }
    }
    return settings;
}

std::array<std::uint16_t, inputCount> plcRegisters(const PlcSnapshot &snapshot, bool commandIsLow,
                                                   const PlcSettings &settings) {
    std::array<std::uint16_t, inputCount> words;
    words.fill(unavailable);
    const auto &reading = snapshot.telemetry;
    if (snapshot.state == State::Recording && reading &&
        std::chrono::steady_clock::now() - reading->receivedAt <= std::chrono::milliseconds(300)) {
        for (std::size_t i = 0; i < reading->means.size(); ++i) {
            const auto [scale, offset] = settings.calibration[i];
            const double value = std::round((reading->means[i] * scale + offset) * 100.0);
            if (value >= -32767 && value <= 32767)
                words[i] = static_cast<std::uint16_t>(static_cast<std::int16_t>(value));
        }
    }
    words[8] = stateCode(snapshot.state);
    words[9] = snapshot.operatorApproval ? snapshot.state == State::Recording
                                         : snapshot.state == State::Ready && commandIsLow;
    return words;
}

struct PlcServer::Connection {
    std::unique_ptr<modbus_t, decltype(&modbus_free)> context{nullptr, modbus_free};
    std::unique_ptr<modbus_mapping_t, decltype(&modbus_mapping_free)> mapping{nullptr,
                                                                              modbus_mapping_free};
    int listener = -1;
    int client = -1;
    void closeClient() {
        if (client != -1) {
            ::close(client);
            client = -1;
        }
    }
    ~Connection() {
        closeClient();
        if (listener != -1)
            ::close(listener);
    }
};

PlcServer::PlcServer(Controller &controller, PlcSettings settings)
    : controller_(controller), config_(std::move(settings)),
      connection_(std::make_unique<Connection>()) {
    auto &socket = *connection_;
    socket.context.reset(modbus_new_tcp(config_.bindAddress.c_str(), config_.port));
    if (!socket.context)
        throw socketError("Creating Modbus TCP context");
    socket.mapping.reset(modbus_mapping_new(0, 0, holdingCount, inputCount));
    if (!socket.mapping)
        throw socketError("Allocating Modbus registers");
    auto *ctx = socket.context.get();
    if (modbus_set_slave(ctx, config_.unitId) == -1 ||
        modbus_set_indication_timeout(ctx, 0, 100000) == -1 ||
        modbus_set_byte_timeout(ctx, 0, 100000) == -1)
        throw socketError("Configuring Modbus TCP context");
    socket.listener = modbus_tcp_listen(ctx, 2);
    if (socket.listener == -1)
        throw socketError("Listening for MGate");
}
PlcServer::~PlcServer() = default;

int PlcServer::port() const {
    sockaddr_in address{};
    socklen_t size = sizeof(address);
    if (::getsockname(connection_->listener, reinterpret_cast<sockaddr *>(&address), &size) == -1)
        throw socketError("Reading Modbus listening port");
    return ntohs(address.sin_port);
}

int PlcServer::handleRequest(Connection &socket, const std::uint8_t *request, int length) {
    auto *ctx = socket.context.get();
    if (length <= tcpHeaderLength || word(request + 2) != 0 || word(request + 4) != length - 6)
        return -1;
    if (request[6] != config_.unitId)
        return modbus_reply_exception(ctx, request, MODBUS_EXCEPTION_GATEWAY_TARGET);
    const auto function = request[tcpHeaderLength];
    if (function != MODBUS_FC_READ_INPUT_REGISTERS && function != MODBUS_FC_READ_HOLDING_REGISTERS &&
        function != MODBUS_FC_WRITE_SINGLE_REGISTER)
        return modbus_reply_exception(ctx, request, MODBUS_EXCEPTION_ILLEGAL_FUNCTION);
    if (length != fixedRequestLength)
        return -1;
    auto readStatus = [&] {
        const auto status = controller_.plcSnapshot();
        if (deviceGeneration_ != status.deviceGeneration) {
            runRequest_.reset();
            deviceGeneration_ = status.deviceGeneration;
        }
        return status;
    };
    auto status = readStatus();
    if (function == MODBUS_FC_WRITE_SINGLE_REGISTER) {
        if (word(request + 8) != 0)
            return modbus_reply_exception(ctx, request, MODBUS_EXCEPTION_ILLEGAL_DATA_ADDRESS);
        const auto requested = word(request + 10);
        if (requested > 1)
            return modbus_reply_exception(ctx, request, MODBUS_EXCEPTION_ILLEGAL_DATA_VALUE);
        // An explicit zero enables START after startup or after hardware reconnect.
        if (requested == 1) {
            if (!runRequest_ || status.state == State::Fault || status.state == State::WaitingForDevices ||
                (*runRequest_ == 0 && !controller_.submit(Event::Start, status.deviceGeneration)))
                return modbus_reply_exception(ctx, request, MODBUS_EXCEPTION_SLAVE_OR_SERVER_BUSY);
        } else if (runRequest_ == 1) {
            controller_.submit(Event::End);
        }
        runRequest_ = requested;
        status = readStatus();
    }
    // Form the whole input table from one status snapshot before replying.
    const auto words = plcRegisters(status, runRequest_ == 0, config_);
    std::copy(words.begin(), words.end(), socket.mapping->tab_input_registers);
    socket.mapping->tab_registers[0] = runRequest_.value_or(0);
    return modbus_reply(ctx, request, length, socket.mapping.get());
}

void PlcServer::serve(std::stop_token stop) {
    auto &socket = *connection_;
    auto *ctx = socket.context.get();
    std::uint8_t request[MODBUS_TCP_MAX_ADU_LENGTH];
    while (!stop.stop_requested()) {
        pollfd fds[] = {{socket.listener, POLLIN, 0}, {socket.client, POLLIN, 0}};
        if (::poll(fds, 2, 50) == -1) {
            if (errno == EINTR)
                continue;
            throw socketError("Polling Modbus sockets");
        }
        if (fds[0].revents & (POLLERR | POLLNVAL | POLLHUP))
            throw std::runtime_error("Modbus listener failed");
        if (fds[0].revents & POLLIN) {
            int client = ::accept4(socket.listener, nullptr, nullptr, SOCK_CLOEXEC);
            if (client == -1) {
                if (errno == EINTR || errno == ECONNABORTED)
                    continue;
                throw socketError("Accepting MGate connection");
            }
            constexpr timeval sendTimeout{0, 100000};
            if (::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout)) != 0) {
                const auto error = socketError("Setting Modbus send timeout");
                ::close(client);
                throw error;
            }
            // Replace the old socket on reconnect while retaining the accepted request level.
            socket.closeClient();
            socket.client = client;
            modbus_set_socket(ctx, client);
            continue;
        }
        if (fds[1].revents & POLLIN) {
            const int length = modbus_receive(ctx, request);
            if (length < 0 || (length > 0 && handleRequest(socket, request, length) < 0))
                socket.closeClient();
        } else if (fds[1].revents) {
            socket.closeClient();
        }
    }
}
} // namespace acquisition
