/** @file PlcServer.hpp
 *  @brief Modbus TCP server interface and PLC register encoding.
 */
#pragma once
#include "Controller.hpp"
#include <stop_token>
#include <string>

namespace acquisition {
/**
 * @brief Linear conversion from a DAQ input voltage to electrode volts or amperes.
 *
 * The engineering value is the input voltage multiplied by scale, plus offset.
 */
struct ChannelCalibration {
    double scale;
    double offset;
};

/** @brief Modbus listener settings and channel calibration in register order. */
struct PlcSettings {
    std::string bindAddress;
    int port;
    int unitId;
    std::array<ChannelCalibration, 8> calibration;
};

/**
 * @brief Validate the Modbus listener configuration and load electrode calibration.
 * @param config Modbus settings with the calibration path already resolved.
 * @return Bind address, port, Unit ID, and the eight channel calibrations.
 */
PlcSettings loadPlcSettings(const Json &config);

/**
 * @brief Encode one consistent Modbus input-register image.
 * @param snapshot Acquisition state and most recent V/I window.
 * @param commandIsLow Whether the PLC has explicitly written RunRequest = 0.
 * @param settings Per-channel scaling and offsets.
 * @return Eight measurement words, acquisition status, and ClearToMelt in register order.
 */
std::array<std::uint16_t, 10> plcRegisters(const PlcSnapshot &snapshot, bool commandIsLow,
                                         const PlcSettings &settings);

/**
 * @brief Serve PLC requests forwarded by the MGate over Modbus TCP.
 *
 * The server handles one gateway connection at a time and retains the accepted
 * RunRequest across reconnects. The request loop runs on its own thread.
 */
class PlcServer {
  public:
    /**
     * @brief Bind and open the Modbus TCP listener.
     * @param controller Acquisition controller that will outlive the server.
     * @param settings Local address, port, Unit ID, and channel calibration.
     */
    PlcServer(Controller &controller, PlcSettings settings);

    /** @brief Close the listener and client connection after the request loop exits. */
    ~PlcServer();
    PlcServer(const PlcServer &) = delete;
    PlcServer &operator=(const PlcServer &) = delete;
    /** @return Bound TCP port, including the actual port if the OS selected it. */
    int port() const;

    /**
     * @brief Accept gateway connections and serve Modbus requests.
     * @param stop Stop token used to exit the request loop before destruction.
     */
    void serve(std::stop_token stop);

  private:
    struct Connection;
    /**
     * @brief Validate a request, apply an accepted command, and send its reply.
     * @param socket Active libmodbus connection and register mapping.
     * @param request Raw Modbus TCP request bytes.
     * @param length Number of received bytes in the request.
     * @return Bytes sent on success or a negative result when the connection should close.
     */
    int handleRequest(Connection &socket, const std::uint8_t *request, int length);
    Controller &controller_;
    PlcSettings config_;
    std::unique_ptr<Connection> connection_;
    std::optional<std::uint16_t> runRequest_;
    std::uint64_t deviceGeneration_ = 0;
};
} // namespace acquisition
