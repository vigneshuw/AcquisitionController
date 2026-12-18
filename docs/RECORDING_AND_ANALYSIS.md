# Case 2 recording and analysis guide

New hardware runs are stored under the profile's `ssd_root`, normally `/data/`. Use a finalized run. The example below uses the 16 December laser-enabled run `run-1797459019767-0` from the previous recording root, `/home/aam-edge/recording/`. It saved 303,784 scans and 3,038 frames. If it has been archived, substitute the archived path or another completed paired run. [Commissioning results](CASE2_COMMISSIONING.md#recorded-evidence)

```text
run-<id>/
├── melt.json              Operator details and run/request identifiers
├── run.json               Applied settings, counts, completion, warnings, and errors
├── vi.bin                 DAQ scans
└── camera/
    ├── config.json        Camera settings and illumination flag
    ├── daq-clock.json     Clock rate, divisor, and frame-count comparison
    ├── index.bin          One 64-byte index record per saved frame
    └── frames_*.bin       Raw pixel chunks
```

An operator-approved run includes `melt.json`. DAQ-only runs omit the camera recording. Failed runs may contain useful partial files.

## Check the manifest and DAQ scans

Run from `Firmware`.

```sh
run=/home/aam-edge/recording/run-1797459019767-0
jq '{run_id, complete, daq, camera, errors, warnings}' "$run/run.json"
jq '{run_id, request_id, composition, total_mass_g}' "$run/melt.json"
stat -c '%s bytes' "$run/vi.bin"

channels=$(jq -r '.settings.daq.channels' "$run/run.json")
rate=$(jq -r '.settings.daq.sample_rate_hz' "$run/run.json")
start=$(jq -r '.settings.daq.start_channel' "$run/run.json")
python3 IDAQ974-VIControl/tests/parse_daq_data.py "$run/vi.bin" \
  --channels "$channels" --sample-rate "$rate" --start-channel "$start" \
  --strict-frames --summary-only
```

For a CSV export, replace `--summary-only` with `--output /tmp/case2-vi.csv`. The parser exports raw DAQ input volts. The file stores interleaved little-endian 64-bit floats in scan order. Its expected byte length is `daq.scans × settings.daq.channels × 8`. A discarded partial tail is counted in the manifest and omitted from the file. [DAQ format and parser](../../IDAQ974-VIControl/docs/acquisition_modes.md#binary-data-layout)

Use the calibration file recorded in `settings.modbus.calibration` for each electrode's channel, scale, and offset. For each value, apply `engineering_value = raw_volts × scale + offset`. With the supplied calibration, channels 0–3 use scale 8 for electrode V, and channels 4–7 use scale 75 for electrode A, with zero offsets. Reconstruct relative DAQ time as `scan_index / sample_rate_hz`. [Calibration file](../../IDAQ974-VIControl/tests/vi_monitor_config.json) · [Modbus scaling and averages](ImplementationSpec/MODBUS.md)

## Read a camera frame

This Python example extracts the first saved **Mono8** frame from the run above to `/tmp/case2-first-frame.pgm`. It reads one index record and seeks to that frame's byte offset in the corresponding chunk.

```sh
python3 - "$run" /tmp/case2-first-frame.pgm <<'PY'
from pathlib import Path
import struct
import sys

camera = Path(sys.argv[1]) / "camera"
with (camera / "index.bin").open("rb") as source:
    index_record = source.read(64)
if len(index_record) != 64:
    raise SystemExit("No complete frame index record")
frame_id, _, _, chunk, offset, size, width, height, pixel_format = (
    struct.unpack_from("<QQqIQIHHH", index_record)
)
if pixel_format != 0 or size != width * height:
    raise SystemExit("This example requires a complete Mono8 frame")
with (camera / f"frames_{chunk:03d}.bin").open("rb") as source:
    source.seek(offset)
    pixels = source.read(size)
if len(pixels) != size:
    raise SystemExit("Camera payload is truncated")
Path(sys.argv[2]).write_bytes(f"P5\n{width} {height}\n255\n".encode() + pixels)
print(f"Exported frame {frame_id}, {width} x {height}")
PY
```

Verify `index.bin` has `camera.saved_frames × 64` bytes. Expected frames are `floor(daq.scans / camera divisor)`. Use the per-frame timestamps and IDs to inspect cadence and gaps. The DAQ stream has no per-scan hardware timestamps, and exact first-frame alignment has yet to be measured. Use the divisor for nominal timing and preserve that limitation in analyses. [Camera index format](../../C350CameraControl/Docs/ImplementationSpec/FUNCTIONAL_SPEC.md#72-index-record-packed-little-endian-64-b)

## Interpret and archive a run

- Review `complete`, `errors`, and `warnings` together. One or two surplus frames may be accepted as a warning with `camera.matches_daq = false`. Keep those frames and the warning with the run. Review incomplete streams separately before using them.
- Allow about **156 MB/s** or **9.3 GB/min** for 1440 × 1080 Mono8 at 100 fps, plus the DAQ and metadata. Check free space before long tests.
- Copy the entire finalized run directory to the archive, including the manifest, metadata, index, and every chunk. Keep a copy of the calibration and acquisition profile used for analysis when they are available. Verify file counts, byte lengths, and checksums against the source before releasing the SSD copy. Retention duration and archive location are operational decisions.
