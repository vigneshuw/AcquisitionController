# EdgePC operations runbook

Use this for startup, network checks, and fault recovery on the commissioned EdgePC. The installed controller and profiles are under `/opt/smartmelting`. For a development launch, start in `/home/aam-edge/SmartMelting/Firmware` and use the documented build procedure. [Build instructions](../README.md#build-both-executables)

## Check the host after boot

```sh
ip -br address show dev enp128s31f6
ip -4 route get 192.168.32.12
ping -c 2 192.168.32.12
sysctl net.ipv6.conf.enp128s31f6.disable_ipv6
systemctl is-active daqnavi_daemon daqnavi_kingservice
ps -ww -C AcquisitionController -o pid,args
findmnt --mountpoint /data
df -h /data
test -w /data
```

| Device | Wired address | Role |
|---|---|---|
| EdgePC `enp128s31f6` | `192.168.32.11/24` | AcquisitionController listens on TCP port 1502, Unit ID 1. |
| Moxa MGate MB3170-G2 | `192.168.32.12/24` | Routes PLC RTU station 1 to `192.168.32.11:1502`. |

The EdgePC's wired profile is defined in `/etc/netplan/99-smartmelting-wired.yaml`. Keep IPv4 and IPv6 link-local enabled on that interface for the local device network. Check for a `fe80::` address and ensure both DAQNavi services are active. The MGate ping checks IPv4 reachability. A Modbus connection check and a fresh PLC status read verify routing.

The hardware profiles use the mounted `/data` filesystem for new recordings. If it is mounted read/write but the controller account lacks write access, grant the account access with `sudo setfacl -m u:aam-edge:rwx /data`, then repeat `test -w /data` as that account.

Use the following remedies only when the corresponding check fails.

| Symptom | Recovery |
|---|---|
| Missing `192.168.32.11` or the MGate listener reports “Cannot assign requested address” | Check Netplan and confirm the selected profile binds to `192.168.32.11`. If the address is absent, `sudo ip address add 192.168.32.11/24 dev enp128s31f6` restores it temporarily. |
| IPv6 disabled or DAQNavi reports `0xE000002C` with no link-local address | Run `sudo sysctl -w net.ipv6.conf.enp128s31f6.disable_ipv6=0`. Verify the address returns. Check chassis reachability with `ping -6 -c 2 fe80::76fe:48ff:fec3:cb34%enp128s31f6`. |
| King Service fails to start | Check `systemctl status daqnavi_kingservice` and `journalctl -b -u daqnavi_kingservice`. If `sudo modprobe biokernbase` reports “Key was rejected by service” after a kernel or driver update, use the signing procedure for the installed module and enrolled key. [Secure Boot recovery](COMMISSIONING_ISSUES.md#edgepc-startup-and-discovery) |
| “Locking PLC recording root” | Check the existing process and the UI state. Stop the existing controller normally while idle or faulted before starting another instance. The process releases the recording lock when it exits. |

The IPv4 and IPv6 commands change the running host configuration. Recheck both settings after reboot. The same signed kernel module can load again on subsequent boots. A replacement driver file may need signing.

## Start and verify

The installed systemd unit uses `/opt/smartmelting/config/case2.operator.json`, with illumination off. The controller reports Ready after both acquisition devices pass their checks. Before switching profiles, check that the selected copy has `modbus.bind_address = "192.168.32.11"`. [Profile guide](../configs/case2/README.md)

```sh
jq .modbus /opt/smartmelting/config/case2.operator.json
sudo systemctl start smartmelting.service
systemctl status smartmelting.service --no-pager
journalctl -u smartmelting.service -n 30 --no-pager
```

Open the [operator UI](http://127.0.0.1:8080/) on the EdgePC. From another machine, keep an SSH tunnel open and use the same browser address. Replace `EDGEPC_HOST` with the EdgePC name or address.

```sh
ssh -N -L 8080:127.0.0.1:8080 aam-edge@EDGEPC_HOST
```

On the EdgePC, inspect the status and MGate connection.

```sh
curl -fsS http://127.0.0.1:8080/api/status | jq
ss -Hnt '( sport = :1502 )'
```

For the full operator profile, check `state = Ready`, camera `connected`, DAQ `last_check_passed`, `synthetic = false`, and `clear_to_melt = false`. The TCP connection should show local `192.168.32.11:1502` and peer `192.168.32.12` in `ESTAB`. Confirm fresh Ready/0 at the PLC before requesting a recording. [HMI acceptance checklist](CASE2_COMMISSIONING.md)

## Stop, switch profiles, or recover

1. Turn **Request Melt** OFF and wait for finalization. Record the run ID and examine its manifest if a fault occurred.
2. At Ready or Fault with no active request or recording, stop the service with `sudo systemctl stop smartmelting.service`, or stop a foreground controller with Ctrl+C.
3. For a normal restart, start the service or launch with the chosen config. For an acquisition fault, correct the issue first, then launch once with `--ack-fault` and the same recording root while the service is stopped. The controller clears the inhibit after required device checks pass.
4. Confirm Ready/0 and complete the fresh zero handshake on the PLC. Use the PLC's **Recover DAQ** action when a PLC-side fault remains latched. [PLC fault recovery](ImplementationSpec/MODBUS.md)

Use `systemctl is-enabled smartmelting.service` to check boot startup. After the UI and PLC checks pass, `sudo systemctl enable smartmelting.service` enables it at boot.

## Installed runtime

The deployment layout under `/opt/smartmelting` keeps executables in `bin/`, JSON profiles in `config/`, the DAQNavi XML and calibration in `share/daq/`, and the browser assets in `share/ui/`. The bundled Modbus and HTTP shared libraries live in `lib/`. The controller includes the compiled camera and iDAQ code. The standalone diagnostic tools include `C350Camera_PulsedAcquire` for laser-enabled capture, `c350_grabEngineTest` for laser-off camera checks, and `VI_AutoAcq` for iDAQ acquisition. The Baumer and DAQNavi SDKs and services are installed separately on the host.

Once the runtime is installed, the standard laser-off operator launch is:

```sh
/opt/smartmelting/bin/AcquisitionController \
  --config /opt/smartmelting/config/case2.operator.json
```

The profiles resolve their assets within the installed runtime. Hardware recordings go to the mounted `/data` filesystem. The service runs as `aam-edge`, requires the `/data` mount, and starts after networking and DAQNavi King Service. For a service pre-start write check on this host, use `ExecStartPre=/bin/sh -c 'test -w /data'`. Reserve `--ack-fault` for explicit operator recovery.
