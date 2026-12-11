# AcquisitionController

Linux C++20 application for one paired V/I and Cavitar C350 recording per melt cycle. The B&R PLC supplies cycle events through the MGate in PLC mode. A local console supplies cycle events in console mode. PFP1 on the DAQ supplies the camera clock.

## Build and run in CLion

1. Open the `AcquisitionController` directory as a CMake project. Its sibling directories must contain the headers matching the two compiled archives. The defaults are `C350CameraControl/cmake-build-debug/libc350.a` and `IDAQ974-VIControl/cmake-build-debug/libvi_daq.a`. Rebuild the respective sibling target after changing its sources or headers. To select other matching builds, set the CMake options `-Dc350_ARCHIVE=/absolute/path/libc350.a` and `-Dvi_daq_ARCHIVE=/absolute/path/libvi_daq.a`.
2. Use the Linux toolchain with the Baumer BGAPI2 GenICam SDK, Advantech DAQNavi SDK, cppzmq/libzmq, nlohmann_json, and libmodbus installed. On Ubuntu the Modbus development package is `libmodbus-dev`. The libraries' standalone applications use the same dependencies. The controller links ZeroMQ because the DAQ archive references it, and disables publishing for Case 2.
3. Copy [case2.example.json](case2.example.json) alongside the original. Set `ssd_root` to an **existing writable directory on the recording SSD**. Confirm the chassis, module, profile and channel selection in Advantech Navigator. Relative paths resolve against the config file. The example requests a 10 kHz scan rate and a camera frame every 100 rising edges. Set the ROI and exposure for a camera configuration supporting that 100 fps rate. Zero width/height request the available sensor extent. Illumination is off.
4. Build the `AcquisitionController` target. In its CLion run configuration set **Program arguments** to `--config /absolute/path/to/your-config.json`. Connect DAQ PFP1 to camera Line0 using the electrical interface in the [Case 2 specification](../C350CameraControl/Docs/ImplementationSpec/FUNCTIONAL_SPEC.md). Run and wait for **Ready**.
5. Enter `START`, wait for **Recording**, then enter `END`. Wait for the final result and **Ready** before starting another run. `STATUS` prints the state and current or most recent run directory. Ctrl+C, SIGTERM, or closing input shuts down the controller. A shutdown during a cycle preserves partial output. A device fault ends the process after cleanup.

For a terminal build and the hardware-independent lifecycle tests, run from this directory:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
./build/AcquisitionController --config case2.example.json
```

## Run with the PLC

Rebuild the sibling `vi_daq` target with the scan-average API before linking the controller. Use the PLC example configuration and set its bind address to the EdgePC IP facing the MGate. The server stays available on stdin EOF. The PLC owns START and the console still accepts STATUS and END. See the [PLC register map and commissioning procedure](docs/ImplementationSpec/MODBUS.md).

## Test PLC communication with synthetic data

Run the `AcquisitionPlcBench` target with `case2.plc.bench.json` for PLC START/STOP and live synthetic V/I. Use the [bench procedure and expected readings](docs/ImplementationSpec/MODBUS.md#bench-test-with-synthetic-vi).

## Output

Each accepted START reserves a fresh directory under the configured root. A successful run contains `vi.bin`, the camera library's `camera/` directory, and `run.json`. The manifest includes settings, device counts, errors, and the completion flag. A run interrupted before both devices open may contain only a subset of the recording files. Use the [implementation specification and bench procedure](docs/ImplementationSpec/FUNCTIONAL_SPEC.md) to verify timing.
