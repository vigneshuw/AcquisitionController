# Case 2 acquisition controller

## Ownership and timing

The PLC owns the melt interval. For local commissioning, START and END entered at the console stand in for its commands. The event source calls `Controller::submit` and can read a thread-safe `snapshot()` containing the state, directory and last finalized result. A future Modbus TCP server on the EdgePC can use these entry points once the PLC register map, request identifiers, and connection settings are agreed. The transport will have to correlate retransmissions across completed cycles using those identifiers.

One camera worker opens the C350 and applies its configuration at startup. It constructs, captures, finalizes, and destroys each DaqClockRecording on that thread. Each accepted START reserves a directory by exclusive directory creation. The controller constructs a fresh IdaqInterface with its fixed output path and arms the camera. Once arming succeeds, a DAQ worker commits the start under the event lock, calls startStreaming(), and monitors DAQ state. Manual mode with PFP1 export starts the sample clock as part of that call. There is no second external start edge.

| State | Behavior |
|---|---|
| Initializing | Load configuration and open/configure the camera. |
| Ready | Accept one START and reserve Arming immediately. |
| Arming | Duplicate START is ignored. END before the DAQ start commitment cancels the cycle. END while the SDK start call is in flight requests an immediate stop. |
| Recording | Published after successful DAQ start. The camera receives with bounded waits. A polling timeout is normal. END requests finalization once. |
| Finalizing | Stop the DAQ and let its callback drain. Continue receiving camera frames during stop. After stop returns, read complete scan counts, call camera finish with that count, and persist the result. |
| Ready, Fault, Stopped | A completed cycle or a clean pre-start cancellation can accept another START. A hardware or recording fault preserves available output and exits. Operator shutdown ends the process. |

## Integrity and failure handling

The initial run manifest marks the run incomplete. Finalization replaces the manifest by rename in the same directory. Run times are Unix milliseconds. The manifest includes resolved configuration, camera readbacks, complete DAQ scans, channel values, discarded partial values, overrun/cache overflow counts, expected/received/saved camera frames, frame-ID gaps, incomplete frames, and the camera library's matchesDaq result. DAQ rate and channel selection are the configuration passed to VIControl. A null device result means statistics were unavailable. An incomplete manifest without a final timestamp identifies an interrupted finalization.

An arming error prevents DAQ start. DAQ start or acquisition errors trigger cleanup. A camera capture exception closes the recording inside c350, so the controller stops the DAQ and preserves the camera files without invoking finish on that closed object. A failed device stop or finish, an unaccepted count mismatch, discarded scan data, or operator shutdown during a run marks the result incomplete. The ordered errors identify the operation and message. If the final manifest cannot be written, the process reports the filesystem error and the last published manifest remains available.

A surplus of one or two saved camera frames is reported as `camera.unpaired_trailing_frames` in `run.json` and as a console warning if every received frame was saved and the camera reports no incomplete frames or frame-ID discontinuities. All frames are retained. The manifest preserves the strict `camera.matches_daq` result as false for a surplus. Missing frames, larger surpluses, incomplete frames, and frame-ID discontinuities still mark the run incomplete.

## Hardware acceptance record

**Deferred check — PFP1 clock timing at DAQ start and stop.** The wired test saved 1,502 consecutive camera frames for 150,177 V/I scans at a divisor of 100. Diagnostic runs estimated 47–89 more clock edges at the camera than complete V/I scans. During commissioning we treat a surplus of up to two frames as trailing. Its position is unverified.

When this check resumes, capture PFP1, camera Line0, and a DAQ acquisition-active signal if available. Compare the clock edges before, during, and after acquisition with the number of logged scans. The trace should establish whether the camera's first frame has the expected V/I scan index.

1. Launch the local configuration from CLion with illumination off. Monitor PFP1 with a scope or logic analyzer, and observe a camera exposure or frame timing signal for comparison. Start the trace before START. Verify PFP1 is quiet while the camera arms.
2. Enter START. At 10 kHz verify a 100 µs rising-edge period, with the first camera trigger at edge 100 and subsequent triggers at 200, 300, etc. Distinguish trigger position from any measured exposure delay.
3. Enter END. Verify the clock ceases as the DAQ stops, with no extra rising edges after shutdown. Compare the measured edge count to the finalized DAQ scans. Check vi.bin bytes equal scans × configured channel count × sizeof(double). Compare saved frames with floor(scans / divisor), check recorded continuity, and account for any reported surplus using the timing trace.
4. Use a first run ending partway through a divisor group, then repeat START/END. Confirm the second cycle's first camera trigger is at its own edge 100 and that the two directories and manifests are independent. Keep both run IDs, measured counts and traces with the bench record.

[Camera Case 2 specification](../../../C350CameraControl/Docs/ImplementationSpec/FUNCTIONAL_SPEC.md) · [V/I DAQ specification](../../../IDAQ974-VIControl/docs/ImplementationSpec/FUNCTIONAL_SPEC.md)
