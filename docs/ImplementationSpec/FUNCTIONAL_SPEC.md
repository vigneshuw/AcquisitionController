# Case 2 acquisition controller

## Ownership and timing

Before each idle DAQ login and each run, the controller validates the selected Navigator XML against the acquisition settings. The operator profile uses channels 0–7, the internal 10 kHz clock, Trigger and Trigger1 set to None, section length 2048, section count 0, and one cycle. After Prepare, the driver checks the applied acquisition settings. The camera mode preserves PFP0 and configures only PFP1 as the AI clock output. DAQ-only mode skips pin configuration.

The PLC owns the melt interval. For local commissioning, START and END entered at the console stand in for its commands. The event source calls `Controller::submit` and can read a thread-safe `snapshot()` containing the state, directory and last finalized result. The Modbus TCP server submits PLC commands through the same interface and reads a separate typed snapshot with acquisition state and the latest complete V/I window. See the [PLC register contract and fault recovery procedure](MODBUS.md).

One camera worker opens the C350 and applies its configuration, then retains the camera session while it responds. It also runs a fresh idle DAQNavi login and configuration check, which opens no recording and starts no sampling clock. Idle check rounds start two seconds apart when they complete within that interval. The DAQ probe runs first so the camera gets checked after the longer DAQNavi session. Readiness expires eight seconds after the oldest successful result when DAQ checks are enabled and four seconds for camera-only checks. An explicit failed check drops readiness immediately. The controller rechecks the required devices before it starts a run. It reopens the same camera by serial and reapplies settings after a lost link. A serial can also be set explicitly with the optional `camera.serial` configuration field.

The worker constructs, captures, finalizes, and destroys each DaqClockRecording on its own thread. Once START passes the final equipment check, the controller reserves a fresh directory and arms the camera. A DAQ worker then commits the start under the event lock, calls startStreaming(), and monitors DAQ state. Manual mode with PFP1 export starts the sample clock in that call.

| State | Behavior |
|---|---|
| Initializing | Load configuration, open and configure the camera, and verify the DAQ. |
| Waiting for devices | Retry an unavailable camera or DAQ with clearance low. Device status identifies which connection is offline. Return to Ready once both checks pass. |
| Ready | Accept a PLC request and enter Waiting for operator in operator approval mode. Bench and console starts go directly to Arming. |
| Waiting for operator | Maintain idle device checks and hold clearance low. Accept valid details for the active request, or cancel on END or device loss. |
| Arming | Duplicate START is ignored. END before the DAQ start commitment cancels the cycle. END while the SDK start call is in flight requests an immediate stop. |
| Recording | Published after successful DAQ start. The camera receives with bounded waits. A polling timeout is normal. END requests finalization once. |
| Finalizing | Stop the DAQ and let its callback drain. Continue receiving camera frames during stop. After stop returns, read complete scan counts, call camera finish with that count, and persist the result. |
| Fault | Preserve available output and inhibit a new melt until operator recovery. A device returning after an in-run fault does not resume the run. |
| Stopped | Operator shutdown ends the process. |

After finalization or a clean cancellation, the controller rechecks the hardware before returning to Ready. In normal recording, short camera timeouts remain permissible. If frames stop, the controller checks the camera link. It also faults on stalled DAQ scan progress after the longer of three seconds or four configured section periods.

## Integrity and failure handling

The initial run manifest marks the run incomplete. Finalization replaces the manifest by rename in the same directory. Run times are Unix milliseconds. The manifest includes resolved configuration, camera readbacks, complete DAQ scans, channel values, discarded partial values, overrun/cache overflow counts, expected/received/saved camera frames, frame-ID gaps, incomplete frames, and the camera library's matchesDaq result. DAQ rate and channel selection are the configuration passed to VIControl. A null device result means statistics were unavailable. An incomplete manifest without a final timestamp identifies an interrupted finalization.

Stopping between channels can leave a partial final DAQ scan. The writer saves complete scans and reports the number of leftover values in `daq.partial_values_discarded` for information only.

An arming error prevents DAQ start. DAQ start or acquisition errors trigger cleanup. A camera capture exception closes the recording inside c350, so the controller stops the DAQ and preserves the camera files without invoking finish on that closed object. A failed device stop or finish, an unaccepted count mismatch, a DAQ overrun or cache overflow, or operator shutdown during a run marks the result incomplete. The ordered errors identify the operation and message. If the final manifest cannot be written, the process reports the filesystem error and the last published manifest remains available.

A surplus of one or two saved camera frames is reported as `camera.unpaired_trailing_frames` in `run.json` and as a console warning if every received frame was saved and the camera reports no incomplete frames or frame-ID discontinuities. All frames are retained. The manifest preserves the strict `camera.matches_daq` result as false for a surplus. Missing frames, larger surpluses, incomplete frames, and frame-ID discontinuities still mark the run incomplete.

## Hardware acceptance record

The paired arc-off PLC HMI sequence completed with the real camera and DAQ, including subsequent laser-enabled runs. See the retained run summary and test status. [Case 2 commissioning checklist](../CASE2_COMMISSIONING.md)

**Pending check for idle reconnect.** With the physical melt output disabled, power-cycle the camera and DAQ independently while idle. Confirm that the UI shows the affected device, status is 7 with clearance low, and restoring both devices requires the fresh zero handshake. Repeat with both devices off at controller launch. During a bench recording, disconnect each device separately and check that the run is incomplete and the fault inhibit survives restoration and restart.

**Deferred check — PFP1 clock timing at DAQ start and stop.** The wired test saved 1,502 consecutive camera frames for 150,177 V/I scans at a divisor of 100. Diagnostic runs estimated 47–89 more clock edges at the camera than complete V/I scans. During commissioning we treat a surplus of up to two frames as trailing. Its position is unverified.

When this check resumes, capture PFP1, camera Line0, and a DAQ acquisition-active signal if available. Compare the clock edges before, during, and after acquisition with the number of logged scans. The trace should establish whether the camera's first frame has the expected V/I scan index.

1. Launch the local configuration from CLion with illumination off. Monitor PFP1 with a scope or logic analyzer, and observe a camera exposure or frame timing signal for comparison. Start the trace before START. Verify PFP1 is quiet while the camera arms.
2. Enter START. At 10 kHz verify a 100 µs rising-edge period, with the first camera trigger at edge 100 and subsequent triggers at 200, 300, etc. Distinguish trigger position from any measured exposure delay.
3. Enter END. Verify the clock ceases as the DAQ stops, with no extra rising edges after shutdown. Compare the measured edge count to the finalized DAQ scans. Check vi.bin bytes equal scans × configured channel count × sizeof(double). Compare saved frames with floor(scans / divisor), check recorded continuity, and account for any reported surplus using the timing trace.
4. Use a first run ending partway through a divisor group, then repeat START/END. Confirm the second cycle's first camera trigger is at its own edge 100 and that the two directories and manifests are independent. Keep both run IDs, measured counts and traces with the bench record.

[Camera Case 2 specification](../../../C350CameraControl/Docs/ImplementationSpec/FUNCTIONAL_SPEC.md) · [V/I DAQ specification](../../../IDAQ974-VIControl/docs/ImplementationSpec/FUNCTIONAL_SPEC.md)
