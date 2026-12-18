# EdgePC operations runbook

Use this for manual controller startup, restart, and fault recovery on the commissioned EdgePC. Start in `/home/aam-edge/SmartMelting/Firmware`. The launch examples use the existing `/tmp/manual-ops-build` build. If the binary or its temporary dependencies have been cleared, use the documented build procedure. [Build instructions](../README.md#build-both-executables)

## Check the host after boot

```sh
ip -br address show dev enp128s31f6
sysctl net.ipv6.conf.enp128s31f6.disable_ipv6
systemctl is-active daqnavi_daemon daqnavi_kingservice
ps -ww -C AcquisitionController -o pid,args
findmnt --mountpoint /data
df -h /data
test -w /data
```

The wired interface should have `192.168.127.10/24` for the MGate and an IPv6 link-local address for iDAQ discovery. Both DAQNavi services should report active. The MGate at `192.168.127.254` connects to TCP port `1502`, Unit ID `1`.

The hardware profiles use the mounted `/data` filesystem for new recordings. If it is mounted read/write but the controller account lacks write access, grant the account access with `sudo setfacl -m u:aam-edge:rwx /data`, then repeat `test -w /data` as that account.

Use the following remedies only when the corresponding check fails.

| Symptom | Recovery |
|---|---|
| Missing `192.168.127.10` or the MGate listener reports “Cannot assign requested address” | Restore it with `sudo ip address add 192.168.127.10/24 dev enp128s31f6` and recheck the interface. |
| IPv6 disabled or DAQNavi reports `0xE000002C` with no link-local address | Run `sudo sysctl -w net.ipv6.conf.enp128s31f6.disable_ipv6=0`. Verify the address returns. Check chassis reachability with `ping -6 -c 2 fe80::76fe:48ff:fec3:cb34%enp128s31f6`. |
| King Service fails to start | Check `systemctl status daqnavi_kingservice` and `journalctl -b -u daqnavi_kingservice`. If `sudo modprobe biokernbase` reports “Key was rejected by service” after a kernel or driver update, use the signing procedure for the installed module and enrolled key. [Secure Boot recovery](COMMISSIONING_ISSUES.md#edgepc-startup-and-discovery) |
| “Locking PLC recording root” | Check the existing process and the UI state. Stop the existing controller normally while idle or faulted before starting another instance. The process releases the recording lock when it exits. |

The IPv4 and IPv6 commands change the running host configuration. Recheck both settings after reboot. The same signed kernel module can load again on subsequent boots. A replacement driver file may need signing.

## Start and verify

```sh
cd /home/aam-edge/SmartMelting/Firmware
/tmp/manual-ops-build/AcquisitionController \
  --config AcquisitionController/configs/case2/case2.operator.json
```

This profile requires both devices and keeps illumination off. For an approved laser capture test or DAQ-only commissioning, select the corresponding profile. [Profile guide](../configs/case2/README.md)

Open the [operator UI](http://127.0.0.1:8080/) on the EdgePC. From another machine, keep an SSH tunnel open and use the same browser address. Replace `EDGEPC_HOST` with the EdgePC name or address.

```sh
ssh -N -L 8080:127.0.0.1:8080 aam-edge@EDGEPC_HOST
```

On the EdgePC, inspect the status and MGate connection.

```sh
curl -fsS http://127.0.0.1:8080/api/status | jq
ss -Hnt '( sport = :1502 )'
```

For the full operator profile, check `state = Ready`, camera `connected`, DAQ `last_check_passed`, `synthetic = false`, and `clear_to_melt = false`. A connected MGate appears as an established TCP peer. Confirm fresh Ready/0 at the PLC before requesting a recording. [HMI acceptance checklist](CASE2_COMMISSIONING.md)

## Stop, switch profiles, or recover

1. Turn **Request Melt** OFF and wait for finalization. Record the run ID and examine its manifest if a fault occurred.
2. At Ready or Fault with no active request or recording, stop the foreground controller with Ctrl+C. For a separately launched process, confirm the PID and use SIGTERM.
3. For a normal restart or profile switch, launch with the chosen config. For an acquisition fault, correct the underlying issue first. Restart once with `--ack-fault` appended and the same recording root. The controller clears the inhibit after required device checks pass.
4. Confirm Ready/0 and complete the fresh zero handshake on the PLC. Use the PLC's **Recover DAQ** action when a PLC-side fault remains latched. [PLC fault recovery](ImplementationSpec/MODBUS.md)

Automatic boot startup and the operator desktop shortcut remain planned. The procedure above uses a manually launched controller.

## Installed runtime

The deployment layout under `/opt/smartmelting` keeps executables in `bin/`, JSON profiles in `config/`, the DAQNavi XML and calibration in `share/daq/`, and the browser assets in `share/ui/`. The bundled Modbus and HTTP shared libraries live in `lib/`. The controller includes the compiled camera and iDAQ code. The standalone camera and iDAQ programs are diagnostic tools. The Baumer and DAQNavi SDKs and services are installed separately on the host.

Once the runtime is installed, the standard laser-off operator launch is:

```sh
/opt/smartmelting/bin/AcquisitionController \
  --config /opt/smartmelting/config/case2.operator.json
```

The profiles resolve their assets within the installed runtime. Hardware recordings go to the mounted `/data` filesystem. When adding systemd startup, run the controller as `aam-edge`, require the `/data` mount, and order startup after networking and DAQNavi King Service. Use the standard operator profile for the service. Reserve `--ack-fault` for explicit operator recovery.
