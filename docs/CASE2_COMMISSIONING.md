# Case 2 commissioning checklist and results

## Paired acquisition through the PLC HMI

Use `case2.operator.json` with the C350 and iDAQ powered, PFP1 wired to Line0 through its electrical interface, and the physical arc output isolated. Keep **Start Melting** OFF throughout the test. Record the selected profile, date, controller build or revision when available, and run ID. [EdgePC startup](EDGEPC_OPERATIONS.md) · [Profile guide](../configs/case2/README.md)

| Step | Expected result |
|---|---|
| Boot and connect | MGate `192.168.32.12` connected to the controller at `192.168.32.11:1502`, camera connected, and DAQ check passed. PLC completes the zero handshake and reads Ready (1) with `ClearToMelt = 0`. |
| Turn Request Melt ON | Status changes to Waiting for operator (8). Clearance stays low. |
| Submit the form | Valid metadata is written to `melt.json`. Arming (2) leads to Recording (3) with clearance high. A short Arming state can fall between PLC polls. |
| Observe capture | Preview receives frames. On a sustained run, DAQ telemetry becomes available after a complete measurement window. |
| Turn Request Melt OFF | Clearance returns low. After Finalizing (4), the controller returns to Ready/0 on successful checks. |
| Inspect the run | `complete=true`, no errors, nonzero full DAQ scans and saved frames, no overruns or cache overflows, and no incomplete frames or frame ID gaps. Review warnings and check saved file sizes. |
| Repeat | A new request and submission produce their own run directory. For a laser-enabled repeat, choose `case2.operator-laser.json` and follow the site's laser procedure before approving capture. |

To check cancellation, turn Request Melt OFF while the UI is waiting for the form. Confirm clearance stays low, the request clears, and a stale submission cannot start recording. [Handshake and automated bench checks](ImplementationSpec/MODBUS.md) · [Recording checks](RECORDING_AND_ANALYSIS.md)

## Recorded evidence

The 16 December 2026 arc-off HMI retest with illumination off completed after a fault acknowledgment. It saved 185,039 DAQ scans and 1,851 camera frames against 1,850 expected. The three later laser-enabled manifests were checked again on 18 December and are summarized here for reference.

| Run ID | DAQ duration | DAQ scans | Camera expected / saved | Result |
|---|---:|---:|---:|---|
| `run-1797457509452-0` | 16.18 s | 161,798 | 1,617 / 1,618 | Complete |
| `run-1797457576929-0` | 41.51 s | 415,099 | 4,150 / 4,151 | Complete |
| `run-1797459019767-0` | 30.38 s | 303,784 | 3,037 / 3,038 | Complete |

Each laser-enabled run reported zero errors, DAQ overruns, cache overflows, incomplete camera frames, and frame ID gaps. Each reported one surplus frame, classified by the controller as an unpaired trailing frame. DAQ file lengths, frame indexes, and payload sizes matched the recorded counts. Sampled image payloads decoded successfully. Recorded frame intervals were about 10 ms across all three runs. The exact location of the surplus frame and the frame-to-scan offset remain unverified. [Known issues](COMMISSIONING_ISSUES.md)

## Open acceptance checks

| Check | Evidence to record |
|---|---|
| Exact PFP1 and Line0 timing | Scope traces at start and stop, first frame on pulse 100, repeatable counter reset, edge count versus saved scans, and exposure delay if precise alignment is required. |
| HMI request cancellation | On the physical HMI, cancel during Waiting for operator and verify that clearance stays low and a stale form cannot start capture. The automated loopback test covers this sequence. |
| Idle reconnect on both devices | Start with each device offline, then with both offline. Verify status 7, device-specific UI indications, clearance low, recovery, and a fresh PLC handshake. |
| In-run device loss | With the arc isolated, interrupt one device at a time. Verify partial files, incomplete manifest, persistent Fault, and explicit recovery. |
| Preview impact | Compare equivalent live runs with the browser open and closed. Check the preview cadence and compare scan/frame counts. |
| Intermittent powered-on zero frames | The 16 December retest passed. If it recurs, preserve the failed run ID and check PFP1 and Line0 during the failure. |
| Recording clearance timing | The current controller can publish Recording and clearance after the DAQ SDK accepts Start, before the first measured scan arrives. First-scan gating remains open. |

[Detailed timing and fault acceptance procedure](ImplementationSpec/FUNCTIONAL_SPEC.md#hardware-acceptance-record)
