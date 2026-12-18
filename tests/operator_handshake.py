"""Exercise production HTTP and Modbus against the loopback-only device bench."""
import http.client
import json
import os
import resource
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

BINARY = Path(sys.argv[1]).resolve()
FIRMWARE = Path(__file__).resolve().parents[2]
RECORD = dict(composition="Nb25Mo25Ta25W25", total_mass_g=10.5, operator_name="Bench",
              melt_count=2, previous_melt_history="Remelt", additional_information="Dry run")


def eventually(check, seconds=5):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.02)
    raise AssertionError("Timed out: " + str(check))


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


class Plc:
    def __init__(self, sock):
        self.sock = sock
        self.tx = 0

    def exchange(self, body):
        self.tx += 1
        self.sock.sendall(struct.pack(">HHHB", self.tx, 0, 1 + len(body), 1) + body)
        header = self.sock.recv(7, socket.MSG_WAITALL)
        tx, protocol, length, station = struct.unpack(">HHHB", header)
        assert (tx, protocol, station) == (self.tx, 0, 1)
        return self.sock.recv(length - 1, socket.MSG_WAITALL)

    def write(self, value, busy=False):
        body = struct.pack(">BHH", 6, 0, value)
        assert self.exchange(body) == (b"\x86\x06" if busy else body)

    def registers(self):
        body = self.exchange(struct.pack(">BHH", 4, 0, 10))
        assert body[:2] == b"\x04\x14"
        return struct.unpack(">10H", body[2:])

    def status(self):
        return self.registers()[8:]


def exercise(tmp, daq_only=False):
    ui_port, plc_port = free_port(), free_port()
    while plc_port == ui_port:
        plc_port = free_port()
    profile = "case2.operator-daq-only.json" if daq_only else "case2.operator.json"
    profile_path = FIRMWARE / "AcquisitionController" / "configs" / "case2" / profile
    config = json.loads(profile_path.read_text())
    modbus = config["modbus"]
    modbus.update(port=plc_port, bind_address="127.0.0.1",
                  calibration=str((profile_path.parent / modbus["calibration"]).resolve()))
    ui = config["manual_ops_ui"]
    ui.update(port=ui_port, asset_root=str((profile_path.parent / ui["asset_root"]).resolve()))
    config["synthetic_camera_fps"] = 100
    path = tmp / "bench.json"
    path.write_text(json.dumps(config))

    def api(route, body=None, expected=200):
        conn = http.client.HTTPConnection("127.0.0.1", ui_port, timeout=2)
        try:
            conn.request("GET" if body is None else "POST", route,
                         body=None if body is None else json.dumps(body),
                         headers={"Content-Type": "application/json"})
            resp = conn.getresponse()
            data = resp.read()
            assert resp.status == expected, (resp.status, data)
            return json.loads(data) if data else None
        finally:
            conn.close()

    def status():
        return api("/api/status")

    def submit(req, expected, **changes):
        return api("/api/melt", dict(RECORD, request_id=req) | changes, expected)

    logpath = tmp / "controller.log"
    with logpath.open("w") as log:
        proc = subprocess.Popen([BINARY, "--config", path], stdout=log, stderr=log,
                                env=dict(os.environ, TMPDIR=str(tmp)), stdin=subprocess.DEVNULL,
                                restore_signals=False)  # Write errors return EFBIG in the disk-failure case.
        try:
            eventually(lambda: "Ready for PLC commands" in logpath.read_text())
            root, = tmp.glob("acquisition-plc-bench-*")
            assert status()["operator_approval"] and status()["synthetic"]
            assert status()["camera"]["connection"] == ("skipped" if daq_only else "connected")
            with socket.create_connection(("127.0.0.1", plc_port), timeout=2) as sock:
                plc = Plc(sock)
                assert plc.status() == (1, 0)
                plc.write(1, busy=True)
                plc.write(0)
                plc.write(1)
                canceled = status()["request_id"]
                assert canceled and plc.status() == (8, 0)
                plc.write(1)
                assert status()["request_id"] == canceled
                plc.write(0)
                assert plc.status() == (1, 0)
                plc.write(1)
                req = status()["request_id"]
                assert req and req != canceled
                submit(canceled, 409)
                for invalid in ("Nb25Mo25Ta25W24.99999999999999999999", "Nb50Nb50", "Xx100"):
                    submit(req, 400, composition=invalid)
                submit(req, 400, total_mass_g=0)
                submit(req, 400, operator_name=" ")
                submit(req, 400, melt_count=1.5)
                time.sleep(2.2)  # A device readiness check must preserve the pending request.
                assert plc.status() == (8, 0) and not list(root.glob("run-*"))
                assert submit(req, 202)["request_id"] == req
                if not daq_only:
                    assert plc.status() == (2, 0)
                submit(req, 202)
                eventually(lambda: plc.status() == (3, 1))
                active = status()
                assert active["clear_to_melt"] and active["state"] == "Recording"
                run = root / active["run_id"]
                metadata = json.loads((run / "melt.json").read_text())
                assert all(metadata[k] == v for k, v in RECORD.items())
                assert metadata["request_id"] == req and metadata["run_id"] == run.name
                if daq_only:
                    assert metadata["daq_only_commissioning"]
                    api("/api/preview/frame", expected=204)
                    eventually(lambda: all(word != 0x8000 for word in plc.registers()[:8]))
                submit(req, 202)
                submit(req, 409, total_mass_g=50)
                plc.write(0)
                assert plc.status()[1] == 0
                eventually(lambda: plc.status() == (1, 0))
                assert not status()["clear_to_melt"] and not status()["request_id"]
                submit(req, 409)
                assert list(root.glob("run-*")) == [run]
                manifest = json.loads((run / "run.json").read_text())
                assert manifest["complete"] and manifest["metadata_file"] == "melt.json"
                if daq_only:
                    assert manifest["camera"] is None and manifest["camera_applied"] is None
                    assert manifest["daq"] is not None and not (run / "camera").exists()
                    return
                plc.write(1)
                submit(status()["request_id"], 202)
                plc.write(0)
                eventually(lambda: plc.status() == (1, 0))
                assert not (root / ".melt-inhibit").exists()

                # Limit only this synthetic process. The small run manifest still fits,
                # while committing the longer melt.json fails before the devices can arm.
                resource.prlimit(proc.pid, resource.RLIMIT_FSIZE, (4096, 4096))
                plc.write(1)
                failed_id = status()["request_id"]
                submit(failed_id, 202, previous_melt_history="a" * 3000, additional_information="b" * 3000)
                eventually(lambda: plc.status() == (5, 0))
                def failed_manifest():
                    for manifest_path in root.glob("run-*/run.json"):
                        manifest = json.loads(manifest_path.read_text())
                        if manifest["request_id"] == failed_id and manifest["errors"]:
                            assert manifest["errors"][0]["operation"] == "metadata.commit"
                            assert not manifest["complete"] and not (manifest_path.parent / "melt.json").exists()
                            return True
                    return False
                eventually(failed_manifest)
                assert (root / ".melt-inhibit").exists()
        except BaseException:
            print(logpath.read_text(), file=sys.stderr)
            raise
        finally:
            proc.terminate()
            proc.wait(5)


with tempfile.TemporaryDirectory(prefix="melt-handshake-") as directory:
    exercise(Path(directory))
with tempfile.TemporaryDirectory(prefix="melt-handshake-daq-only-") as directory:
    exercise(Path(directory), daq_only=True)
