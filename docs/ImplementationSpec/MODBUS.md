# B&R PLC interface through MGate MB3170-G2

The B&R PLC is the Modbus RTU client. The MGate connects to the AcquisitionController Modbus TCP server on the EdgePC. The EdgePC updates its own input-register image from the DAQ. The PLC reads that image every 100 ms.

On the commissioned wired subnet, the MGate's own address is `192.168.32.12/24`. Its route for RTU station 1 targets the EdgePC at `192.168.32.11:1502` with TCP Unit ID 1. [EdgePC network checks](../EDGEPC_OPERATIONS.md#check-the-host-after-boot)

| Table | Zero-based offset | Name | Meaning |
|---|---:|---|---|
| Holding | 0 | RunRequest | FC06 writes 1 to start or 0 to stop. FC03 reads the last accepted value, or 0 before a new handshake. |
| Input | 0–3 | Voltage1–Voltage4 | Signed INT16 in hundredths of a volt. |
| Input | 4–7 | Current1–Current4 | Signed INT16 in hundredths of an ampere. |
| Input | 8 | AcquisitionStatus | 0 Initializing, 1 Ready, 2 Arming, 3 Recording, 4 Finalizing, 5 Fault, 6 Stopped, 7 Waiting for devices, 8 Waiting for operator. |
| Input | 9 | ClearToMelt | In operator approval mode, 1 during the approved recording. In bench mode, 1 when Ready with a fresh device check and an accepted zero. |

Use one **FC04, offset 0, quantity 10** for an atomic read. Decode measurement words as signed 16-bit two's complement and divide by 100. The reserved word `0x8000` (signed `-32768`) means unavailable. The server reports it outside Recording, before the first complete window, after 300 ms without a fresh completed window, or for a nonfinite or unrepresentable channel value. A valid zero means zero V or A.

Each window contains 100 ms of complete DAQ scans, or 1,000 scans at 10 kHz. The mean uses CH0–CH3 for voltage and CH4–CH7 for current. Each channel uses the scale and offset in the configured electrode file. The supplied file uses `8 × input V` for electrode V and `75 × input V` for electrode A. The server exposes the latest complete window. Driver and RTU timing can cause a poll to see the same window twice or miss a window. The underlying scan file remains full rate. The driver's section size and LAN/RTU timing determine update latency.

## Operator approval sequence

Select `modbus.handshake = "operator_approval_v1"` with the UI enabled. The laser-off operator profile uses the hardware bench addresses and recording SSD. An omitted handshake selects the original bench protocol. [Case 2 configuration guide](../../configs/case2/README.md)

1. At Ready, write FC06 offset 0 = 0 and confirm FC04 input offsets 8 and 9 read `1 / 0` together.
2. **Request Melt** writes 1. The EdgePC holds `8 / 0` while polling device health. An explicit zero cancels the pending request. Duplicate ones retain its identity.
3. Submit the operator form for this request. An accepted submission transitions to `2 / 0`. The controller persists the metadata, arms the camera and starts the DAQ. A successful start produces `3 / 1`. The separate **Start Melting** action and physical interlocks belong to the PLC.
4. For an arc-off test, observe clearance with the physical arc output isolated and **Start Melting** off. Turn **Request Melt** off. FC06 zero immediately withdraws clearance. Expect `4 / 0` during finalization and `1 / 0` after fresh device checks. A short intermediate state can fall between PLC polls.
5. A pending request expires on device loss or controller restart. After recovery, write zero when Ready before making a new request. A recording fault latches state 5. A failed or stale PLC read blocks physical start.

For an arc-isolated DAQ-only dry run, use `configs/case2/case2.operator-daq-only.json`. The same handshake delivers real V/I samples and clearance after DAQ start. The camera is skipped, and the controller skips programmable-pin configuration. The UI labels the mode, and the recording manifest and `melt.json` identify the test. Use `configs/case2/case2.operator.json` for the next run that requires both devices.

## Bench PLC sequence

1. On startup, after Waiting for devices (7), or after operator fault recovery, wait for Ready (1), then write 0. Wait for a fresh FC04 response with Ready and ClearToMelt 1. Treat a failed or stale read as no permission for a new melt. A readback of 0 from the holding register does not substitute for the write.
2. Write 1 to request a run. Read back status until Recording. A write acknowledgement means the controller accepted the request level. Recording confirms that the camera armed and the DAQ started.
3. Poll the ten input registers at 10 Hz. Write 0 at melt end, then wait for Ready and ClearToMelt 1 before the next cycle. A duplicate of an accepted command has the same effect as a single write. An uninitialized or busy START receives exception 06 (server busy). A rejected write leaves the accepted request level intact. After reconnecting in an active melt, send the intended current request level. To stop the current run, write 0.
4. If the EdgePC reports Fault, inhibit the next melt. Loss of the PLC communication link leaves recording running. An operator can use local `END` while that link is down. A camera or DAQ fault during a run preserves partial data and requires operator recovery.

During an idle device outage the controller stays available and rejects START. After both devices return it discards prior request state and returns to Ready with clearance still low until the new zero write. If a final equipment check fails just after accepting START, the controller goes back to Waiting for devices without starting acquisition.

A fault stays readable on Modbus after the acquisition worker finishes cleanup. The controller keeps a `.melt-inhibit` marker in the configured recording root. It also creates this marker before arming so a process interruption during a cycle leaves the system inhibited. Recovery uses the same recording root. Diagnose the fault using process output and the latest `run.json`, stop the process, and run it once with `--config FILE --ack-fault`. Successful camera initialization and DAQ login/configuration release the inhibit. The PLC must complete the zero handshake again. Keep `--ack-fault` out of automatic launch settings so a restart still requires an operator decision.

## Commission the gateway

1. Copy `configs/case2/case2.plc.example.json` alongside the original. Set the recording root to a writable SSD directory and change `modbus.bind_address` from loopback to `192.168.32.11` for the commissioned EdgePC. Use TCP port 1502 and Unit ID 1. Keep the calibration path pointing to the appropriate electrode file if you move the configuration.
2. In the MGate web console at `192.168.32.12`, select Transparent mode with **Serial Port 1** on the clients side and **TCP/IP** on the servers side. Set Serial Port 1 to RS-232 and Modbus RTU. Match the PLC's baud rate, parity, stop bits, and flow control. In Modbus ID routing, route RTU station 1 to `192.168.32.11:1502` with TCP Unit ID 1. [Moxa configuration guide](https://www.moxa.com/getmedia/911aeb9a-60eb-437e-8b64-5693e9396a86/moxa-mgate-mb3170-g2-mb3270-g2-mb3470-g2-series-manual-v1.1.pdf#page=75)
3. Run AcquisitionController with that configuration. Use the PLC to read the two status words, then complete the zero handshake. Confirm that the selected RS-232 settings support the ten-register read at a 100 ms polling interval using the MGate Traffic Monitor and PLC diagnostics.
4. On the bench, run two cycles and compare stable input values in the PLC to calibrated means computed from the corresponding `vi.bin` scans. Verify START, STOP, Ready/ClearToMelt, reconnect during Recording, and fault visibility and inhibit. Verify operator recovery reinitializes both devices before the next cycle.

## Bench test with synthetic V/I

Build and run the **AcquisitionPlcBench** target. This target uses the same Modbus server and acquisition state machine as the production controller. It links synthetic devices and writes a `run.json` for each accepted cycle in a fresh temporary directory printed at startup.

1. Copy `configs/case2/case2.plc.bench.json` alongside the original as `case2.plc.bench.site.json`. Set its bind address to `192.168.32.11`, TCP port to `1502`, and Unit ID to `1` for the active MGate route. For a local client, use loopback and a spare port.
2. Build and launch from the Firmware directory. In CLion select **AcquisitionPlcBench** and pass the same `--config` argument.

   ```sh
   cmake --build AcquisitionController/cmake-build-debug --target AcquisitionPlcBench
   ./AcquisitionController/cmake-build-debug/AcquisitionPlcBench --config AcquisitionController/configs/case2/case2.plc.bench.site.json
   ```

3. With the PLC's physical melt output disabled for the bench test, have it write FC06 value 0 to holding offset 0. Read FC04 offset 0, count 10. Expect status 1, ClearToMelt 1, and eight unavailable values.
4. Write FC06 value 1. Expect Arming (2), then Recording (3), with ClearToMelt 0. After the first synthetic window, the registers alternate between the following patterns every 100 ms with the supplied calibration. Polls may repeat or skip a pattern depending on timing.

   | Register values in engineering units | Pattern A | Pattern B |
   |---|---|---|
   | V1, V2, V3, V4 | 8.00, 16.00, 24.00, 32.00 V | 8.08, 16.08, 24.08, 32.08 V |
   | I1, I2, I3, I4 | 37.50, 75.00, 112.50, 150.00 A | 38.25, 75.75, 113.25, 150.75 A |

5. Write FC06 value 0. Expect Finalizing (4), then Ready (1) and ClearToMelt 1. Verify the terminal reports a completed cycle and the run manifest contains `"synthetic": true` in its settings. Repeat START and STOP to check that a second cycle gets a new run directory. Keep one EdgePC server bound to the MGate's destination address and port.
