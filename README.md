# AcquisitionController

Linux C++20 application for recording iDAQ voltage and current samples and Cavitar C350 frames. The B&R PLC sends recording requests through the Moxa MGate, or a local console starts and stops a standalone test. In paired hardware mode, the iDAQ sends its sampling clock from PFP1 to camera Line0.

## Folder structure

```text
AcquisitionController/
├── CMakeLists.txt    Build targets for the controller, simulated bench, and tests
├── README.md
├── configs/case2/    JSON profiles and a guide to choosing and using them
├── docs/             Functional specification, Modbus contract, and commissioning notes
├── src/              Shared entry point, state machine, device adapters, and servers
└── tests/            Synthetic devices and automated lifecycle and handshake tests
```

[src/main.cpp](src/main.cpp) is the entry point for both executables. `AcquisitionController` links to the real iDAQ and camera adapters. `AcquisitionPlcBench` uses simulated devices and exercises the same acquisition state machine and Modbus server.

## Documentation

- [System overview](docs/SYSTEM_OVERVIEW.md) shows the hardware connections and HMI sequence.
- [EdgePC operations runbook](docs/EDGEPC_OPERATIONS.md) covers boot checks, launch, SSH access, and fault recovery.
- [Case 2 commissioning checklist](docs/CASE2_COMMISSIONING.md) records passing runs and open acceptance checks.
- [Recording and analysis guide](docs/RECORDING_AND_ANALYSIS.md) covers integrity checks, export, and archiving.
- [Case 2 configuration guide](configs/case2/README.md) describes all supported profiles.

## Build both executables

Use CMake and a Linux C++20 compiler. Install the Baumer BGAPI2 GenICam and Advantech DAQNavi SDKs and the development packages for cppzmq/libzmq, nlohmann_json, Modbus, and libxml2. Profiles with the operator UI also require pkg-config, cpp-httplib, and OpenSSL development files. The current CMake configuration checks the hardware SDKs and archives even when you select only the simulated bench target. The bench itself runs without hardware.

From the `Firmware` directory, build the sibling libraries, then configure and build the controller project.

```sh
cmake -S C350CameraControl -B C350CameraControl/cmake-build-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build C350CameraControl/cmake-build-debug --target c350 --parallel
cmake -S IDAQ974-VIControl -B IDAQ974-VIControl/cmake-build-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build IDAQ974-VIControl/cmake-build-debug --target vi_daq --parallel
cmake -S AcquisitionController -B AcquisitionController/build \
  -DCMAKE_BUILD_TYPE=Debug -DACQUISITION_MANUAL_OPS_UI=ON
cmake --build AcquisitionController/build --parallel
ctest --test-dir AcquisitionController/build --output-on-failure
```

CMake finds the sibling archives in the build directories shown above. To use other builds, pass `-Dc350_ARCHIVE=/absolute/path/libc350.a` and `-Dvi_daq_ARCHIVE=/absolute/path/libvi_daq.a` when configuring AcquisitionController. Rebuild a sibling library after changing its sources or headers. On the EdgePC, you can also rebuild the existing configured tree with `cmake --build /tmp/manual-ops-build --parallel` and use its executables in the launch commands below.

## Run the hardware controller

Choose a hardware profile from the [Case 2 configuration guide](configs/case2/README.md). Verify that `ssd_root` is an existing writable directory and that the DAQ settings match Advantech Navigator. For the EdgePC installation, set `modbus.bind_address` to `192.168.32.11` in the profile you run. The MGate at `192.168.32.12` routes station 1 to `192.168.32.11:1502`. For a paired test, connect PFP1 to camera Line0 through the specified electrical interface. Relative paths in a profile resolve from the directory containing the JSON file. [Camera and clock specification](../C350CameraControl/Docs/ImplementationSpec/FUNCTIONAL_SPEC.md#12-case-2--daq-sample-clock-on-line0)

**PLC HMI with operator approval.** From `Firmware`, launch the standard profile with camera illumination off.

```sh
./AcquisitionController/build/AcquisitionController \
  --config AcquisitionController/configs/case2/case2.operator.json
```

For arc-isolated commissioning, keep **Start Melting** OFF. Wait for **Ready**, turn **Request Melt** ON, and submit the [operator form](http://127.0.0.1:8080/) when the controller shows **Waiting for operator**. After **Recording** appears, turn **Request Melt** OFF to stop and finalize. Check the run manifest for completion and device counts. After resolving a latched fault, append `--ack-fault` for the recovery launch. [PLC handshake and fault recovery](docs/ImplementationSpec/MODBUS.md#operator-approval-sequence)

**Standalone recording.** Use the console profile with the same executable.

```sh
./AcquisitionController/build/AcquisitionController \
  --config AcquisitionController/configs/case2/case2.example.json
```

Wait for **Ready**, type `START`, then type `END` to stop. `STATUS` prints the state and current run directory. Wait for **Ready** before starting another run. Stop an idle controller with Ctrl+C before switching profiles.

## Run the simulated bench

For a local Modbus and UI test, use the synthetic UI profile. It listens for Modbus TCP on `127.0.0.1:15020` and serves the [local UI](http://127.0.0.1:8080/). If another process already uses the UI port, use a copy of the profile alongside the original and change `manual_ops_ui.port`.

```sh
./AcquisitionController/build/AcquisitionPlcBench \
  --config SmartMeltingManualOpsUI/bench.example.json
```

Use Modbus Unit ID 1. Write FC06 value 0 to holding register offset 0, then poll FC04 offsets 0–9. After Ready (1) with clearance 1, write value 1. During Recording (3), read the synthetic V/I registers and view the synthetic preview. Write value 0 to finalize. The bench prints the temporary directory containing its run manifests.

For a physical PLC/MGate link test with synthetic devices, use a copy of `AcquisitionController/configs/case2/case2.plc.bench.json` with `modbus.bind_address` set to `192.168.32.11` and port `1502`. Stop the idle hardware controller before using its port for the bench, and keep the arc isolated during the link test. [Expected bench register values](docs/ImplementationSpec/MODBUS.md#bench-test-with-synthetic-vi)

In CLion, open `AcquisitionController` as a CMake project, select the executable target, and set **Program arguments** to `--config /absolute/path/to/profile.json`. Enable `ACQUISITION_MANUAL_OPS_UI` in the CMake profile when using an operator or UI bench profile.

## Output

Hardware profiles write one run directory per cycle under `ssd_root`, which defaults to `/data` in the supplied examples. A paired run contains `vi.bin`, camera frames and their index under `camera/`, and `run.json` with the settings, device counts, errors, warnings, and completion flag. Operator profiles also save `melt.json`. The simulated bench writes synthetic run manifests to a separate temporary root. [Functional specification](docs/ImplementationSpec/FUNCTIONAL_SPEC.md) · [Commissioning issues and fixes](docs/COMMISSIONING_ISSUES.md)
