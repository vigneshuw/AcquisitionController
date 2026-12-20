# Case 2 configurations

Case 2 starts and stops acquisition in software. When the camera is enabled, the iDAQ exports its sampling clock on PFP1 to the C350's Line0. The paired hardware profiles record eight DAQ channels at 10 kHz and request one camera frame per 100 clock pulses.

## Choose a profile

| Profile | Use it for | How to operate it |
|---|---|---|
| [case2.operator.json](case2.operator.json) | Standard PLC HMI test or operation with real iDAQ and C350, illumination off | Use the operator approval sequence below. |
| [case2.operator-laser.json](case2.operator-laser.json) | PLC HMI test with real iDAQ and C350, laser illumination enabled for capture | Use the same operator approval sequence. Secure the laser area before submitting the form, which arms the camera. |
| [case2.operator-daq-only.json](case2.operator-daq-only.json) | Arc-isolated PLC HMI commissioning with real iDAQ and no camera | Use the operator approval sequence. The UI identifies DAQ-only mode, and the controller skips camera and programmable-pin setup. |
| [case2.example.json](case2.example.json) | Standalone camera and iDAQ test, illumination off | Start the hardware controller and wait for Ready. Type `START`, then `END` to finish. Use `STATUS` to check the state. |
| [case2.plc.example.json](case2.plc.example.json) | Local Modbus TCP test with real iDAQ and C350, illumination off | Use the original PLC handshake below. Connect the client on the EdgePC to `127.0.0.1:1502`. |
| [case2.hardware-bench.json](case2.hardware-bench.json) | Original PLC handshake through the MGate with real iDAQ and C350, illumination off | Use the original PLC handshake below. The UI displays device state and preview during capture. |
| [case2.laser-test.json](case2.laser-test.json) | Original PLC handshake through the MGate with real iDAQ and C350, laser illumination enabled | Use the original PLC handshake below. Secure the laser area before sending START, which arms the camera. For a laser test with the current Request Melt form workflow, select `case2.operator-laser.json`. |
| [case2.plc.bench.json](case2.plc.bench.json) | PLC link and register test with synthetic devices | Run `AcquisitionPlcBench` and use the original PLC handshake below. The bench prints its temporary recording directory at startup. |

## Launch

Run from the `Firmware` directory. With the existing EdgePC build, select the desired hardware profile by changing the filename.

```bash
cd /home/aam-edge/SmartMelting/Firmware
/tmp/manual-ops-build/AcquisitionController --config AcquisitionController/configs/case2/case2.operator.json
```

For the synthetic PLC bench, use the separate executable.

```bash
/tmp/manual-ops-build/AcquisitionPlcBench --config AcquisitionController/configs/case2/case2.plc.bench.json
```

In CLion, choose the corresponding target and set **Program arguments** to `--config /absolute/path/to/Firmware/AcquisitionController/configs/case2/<profile>`. For fresh builds, see the [controller build instructions](../../README.md) and enable `ACQUISITION_MANUAL_OPS_UI` for profiles that serve the operator UI.

Stop an existing controller normally while idle before switching profiles. Hardware profiles use `/data` and reserve one run directory per recording. Before launching on another machine, set `ssd_root` to an existing writable directory and match the chassis, module, profile, and Modbus address to the installation. Relative paths for the DAQ XML, calibration and UI assets resolve from the JSON file's directory. Keep customized copies alongside the originals or update those paths.

On the commissioned EdgePC, set `modbus.bind_address` to `192.168.32.11` in each MGate-facing profile you use. Verify this field in repository examples and any older installed copies before launching. The MGate uses `192.168.32.12/24` and routes station 1 to `192.168.32.11:1502`, Unit ID `1`. The UI listens locally at `http://127.0.0.1:8080/`. After resolving a latched hardware fault, append `--ack-fault` for the recovery launch. [EdgePC network checks](../../docs/EDGEPC_OPERATIONS.md#check-the-host-after-boot)

## Start and stop a test

**Operator approval.** For an arc-isolated HMI test, keep **Start Melting** OFF. Wait for **Ready (1)** with `ClearToMelt = 0`, turn **Request Melt** ON, and open the [operator form](http://127.0.0.1:8080/). At **Waiting for operator (8)**, submit the form and confirm **Recording (3)** with `ClearToMelt = 1`. Turn **Request Melt** OFF to finalize. Check `run.json` for the completion flag and expected DAQ and camera counts. The DAQ-only profile records DAQ scans and operator metadata.

**Original PLC handshake.** Send FC06 `0` to holding register offset 0. Poll FC04 starting at input offset 0 for ten registers. Once status and clearance show **Ready (1)** and `1`, send FC06 `1` to record. Send FC06 `0` again to stop. Use the same command sequence for the synthetic bench, which reports synthetic V/I values. Keep arc power isolated during bench testing. [Modbus register map and bench procedure](../../docs/ImplementationSpec/MODBUS.md)
