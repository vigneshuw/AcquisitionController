# SmartMelting commissioning issues and fixes

Updated 18 December 2026. This record covers the B&R PLC, Moxa MGate, EdgePC acquisition controller and operator UI, Advantech iDAQ, and Cavitar C350.

**Latest result.** The 16 December PLC HMI retest completed after an acknowledged controller restart. The subsequent three laser-enabled tests also completed. Each logged one unpaired trailing frame as a warning, with zero DAQ overruns, cache overflows, incomplete camera frames, and frame ID gaps. The earlier powered-on zero-frame fault remains unexplained. [Run counts and acceptance evidence](CASE2_COMMISSIONING.md#recorded-evidence)

## DAQ and camera acquisition

| Symptom | Finding | Fix and verification |
|---|---|---|
| Idle UI alternated between Ready and Waiting for DAQ about every few seconds | Successful SDK login and configuration checks could take about five seconds. The previous four-second freshness limit expired even while the device was healthy. | Schedule checks start-to-start, timestamp successful completion, check the DAQ before the camera, and allow eight seconds for rounds that include the DAQ. An explicit device failure still drops readiness immediately. A 40-second real-iDAQ check stayed Ready after initialization. |
| Devices powered down while idle | Long shutdowns require the controller to tolerate missing devices and detect their return. | Idle checks retry and publish per-device status. The full profile requires both devices before Ready. Loss during recording still faults the run. Simulated reconnect and recording-loss tests passed. Physical power-cycle acceptance for both devices remains pending. |
| SDK accepted Start, but no scans arrived and the stopped callback timed out | Live Navigator channel reads worked while buffered reads failed. Direct Linux buffered reads also returned zero values and `0xA0000008` (timeout). The saved XML selected PFP0/PFP1 for Trigger/Trigger1 and used 1,024 samples per section. The operator JSON overrode the length to 1,000. The controller also set both pins to input before enabling clock output. | Align XML and hardware configurations with the working Navigator settings below. Remove intermediate pin-input writes. The operator recovered buffered AI after rebooting the chassis and reuploading the profile. Subsequent full-profile recording verified sustained DAQ data. The reboot, profile upload, and software changes were not isolated sufficiently to attribute every timeout to one cause. |
| A few leftover DAQ values marked a run incomplete | Stopping partway through an eight-channel scan left four values in run `1797009628671-0`. The driver reported zero overruns and zero cache overflows. | Save only complete scans and record the tail count in `daq.partial_values_discarded`. A partial tail alone no longer raises `daq.integrity`. The latest run discarded four values and reported only the camera error. Overruns and cache overflows still fault. |
| One surplus camera frame at stop | Run `1797010506925-0` saved 9,318 frames against 9,317 expected. | Finalization records a warning for one or two surplus frames if all received frames were saved, with no incomplete frames or frame-ID discontinuities. The strict comparison remains in `camera.matches_daq`. This run completed with a warning. |
| Zero camera frames with the C350 off on 15 December | Run `1797374772598-0` logged 456,628 complete DAQ scans and zero of 4,566 expected frames. The image file and frame index were empty. | An intentional arc-isolated DAQ-only test uses `case2.operator-daq-only.json`. Use the full profile with the C350 powered for a combined recording. |
| Zero camera frames with the C350 powered on 16 December | Run `1797456734702-0` accepted camera arming, logged 336,740 DAQ scans, and received zero camera frames. A free-running camera probe then delivered two complete test frames. A separate DAQ-clock probe confirmed the conversion-clock junction routed to PFP1 as an output during acquisition and received 201 complete camera frames in about two seconds. | **Retest passed.** The production binary and camera/DAQ settings first completed an isolated console run with 125 of 125 frames and no errors or warnings. The PLC HMI retest then passed after an acknowledged controller restart. The cause remains open. If zero frames recur, measure the PFP1 and Line0 clock during the failed run before changing settings. |
| Recording and clearance can precede the first saved scan | The controller publishes Recording after the SDK accepts Start. A failed acquisition can therefore briefly satisfy Recording/clearance before the no-progress check fires. | **Open.** Requiring measured scan progress before granting clearance has been proposed. Current commissioning evidence for successful acquisition is a nonzero saved scan count. |

**Verified operator profile.** Channels 0–7, internal clock at 10,000 Hz, Trigger and Trigger1 both None, section length 2,048 samples per channel, section count 0 (continuous), one cycle. The controller checks the XML before idle DAQ setup and before each run, then checks the applied settings after Prepare. Full camera mode preserves PFP0 and configures only PFP1 as AI clock output. DAQ-only mode skips pin configuration. [Navigator XML](../../IDAQ974-VIControl/profile/VI_daq_profile.xml) · [Operator configuration](../configs/case2/case2.operator.json)

## EdgePC startup and discovery

| Symptom | Finding | Recovery and scope |
|---|---|---|
| `Listening for MGate: Cannot assign requested address` | The configured bind address was absent from the EdgePC's wired interface. This also occurs if a profile still uses an address from the previous subnet. | Verify `192.168.32.11/24` on `enp128s31f6` and `modbus.bind_address = "192.168.32.11"` in the profile being launched. Check the persistent Netplan settings first. [EdgePC network checks](EDGEPC_OPERATIONS.md#check-the-host-after-boot) |
| Protobuf index assertion at startup, King Service failed, and `modprobe biokernbase` reported “Key was rejected by service” | After booting Ubuntu kernel 7.0.0-48, Secure Boot rejected the unsigned Advantech module. The existing Machine Owner Key was already enrolled. | Sign the matching module, load it, and restart King Service using the sequence below. Recovery was confirmed. Recheck after a kernel or driver replacement. |
| DAQ login failed with `0xE000002C`, “The managed edge was not found” | During the observed incident both DAQNavi services were active and the MGate was reachable over IPv4, but IPv6 was disabled on the wired interface. DAQNavi discovery used an IPv6 link-local address. Login failed before profile setup. | Restore IPv6 with `sudo sysctl -w net.ipv6.conf.enp128s31f6.disable_ipv6=0`. Check `ip -6 -br addr show dev enp128s31f6` and `ping -6 -c 2 fe80::76fe:48ff:fec3:cb34%enp128s31f6`. The idle controller retries. This is a runtime setting. |
| `Locking PLC recording root: Resource temporarily unavailable` | Another controller can hold the exclusive lock on the same recording root. | Inspect `ps -ww -C AcquisitionController -o pid,args`. Use the existing process or stop it normally while idle before switching profiles. Keep the lock file in place. |
| UI still showed Synthetic Ready after refresh | The synthetic bench and hardware controller can serve the same UI address. Browser refresh alone cannot switch the backend. | Check `http://127.0.0.1:8080/api/status` and process arguments. For hardware, use `AcquisitionController` and confirm `synthetic:false`. That response was verified during commissioning. |
| Rebuild in /tmp could not find Modbus or HTTP development dependencies | The recreated build directory lacked the previous dependency setup. | Reuse the project-local Modbus installation and configure the UI build with cpp-httplib, OpenSSL and Brotli development files. The controller was rebuilt at `/tmp/manual-ops-build/AcquisitionController`. Temporary dependencies can disappear when /tmp is cleared. |

For the observed Secure Boot failure, the following sequence uses the enrolled EdgePC key and the installed module for the running kernel. Confirm the service reports `active`.

```bash
sudo "/usr/src/linux-headers-$(uname -r)/scripts/sign-file" sha256 \
  /var/lib/shim-signed/mok/MOK.priv /var/lib/shim-signed/mok/MOK.der \
  "$(modinfo -n biokernbase)" &&
sudo modprobe biokernbase &&
sudo systemctl restart daqnavi_kingservice &&
systemctl is-active daqnavi_kingservice
```

## PLC and MGate handshake

| Symptom | Finding | Recovery and verification |
|---|---|---|
| Request Melt unavailable or form never requested | The legacy PLC contract expected Ready with clearance high before START. Operator approval mode begins at Ready with clearance low. The laser-test profile uses the legacy contract. | Pair the updated HMI/PLC logic with `case2.operator.json`. Confirm a fresh Ready/0, Request Melt, Waiting for operator/0, form submission, then Recording/1. Physical Start Melting is a separate HMI action. |
| PLC PortReady true, StopPending true, driver timeout 20220 | The Moxa serial trace showed a repeatable one-byte frame shift. Each request's final CRC byte appeared at the start of the next displayed frame, yielding apparent stations 202 and 13 and Wrong CRC. | Verify station 1, serial settings 115200 8N1, and the current route from the MGate at `192.168.32.12` to `192.168.32.11:1502`. Compare a timestamped PLC transmit trace with Moxa receive framing. The startup STOP should be `01 06 00 00 00 00 89 CA` and receive a matching echo. Later recording confirms requests reached the EdgePC. The exact serial-side correction was not documented. |

For commissioning with arc power isolated, keep **Start Melting OFF**. A successful combined test ends with `complete=true`, nonzero `daq.scans` and `camera.saved_frames`, and any warnings reviewed. A latched EdgePC acquisition fault requires correction of the underlying issue and an acknowledged controller restart (`--ack-fault`). The PLC's Recover DAQ action repeats its STOP/Ready handshake. [Modbus contract](ImplementationSpec/MODBUS.md) · [Controller functional specification](ImplementationSpec/FUNCTIONAL_SPEC.md)
