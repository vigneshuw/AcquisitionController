# SmartMelting Case 2 system overview

The B&R PLC owns physical melt control and machine interlocks. The EdgePC records operator details, iDAQ voltage and current scans, and camera frames in one run directory. The iDAQ supplies the sampling clock that triggers the camera.

```mermaid
flowchart LR
    Operator["Operator"] --> HMI["B&R HMI"]
    Operator --> Browser["Operator browser"]
    HMI --> PLC["B&R PLC"]
    PLC <-->|Modbus RTU| MGate["Moxa MGate MB3170-G2 (192.168.32.12)"]
    subgraph EdgePC["EdgePC (192.168.32.11)"]
        Controller["AcquisitionController"]
        UI["Local operator UI"]
        SSD["Recording SSD"]
        UI <-->|Loopback HTTP| Controller
        Controller --> SSD
    end
    Browser --> UI
    MGate <-->|Modbus TCP 1502, Unit ID 1| Controller
    Controller <-->|DAQNavi over Ethernet| DAQ["iDAQ-974 / iDAQ-841"]
    Controller <-->|USB3 Vision| Camera["Cavitar C350"]
    DAQ -->|"PFP1 clock via level shifter → Line0"| Camera
```

The EdgePC and MGate share the `192.168.32.0/24` wired subnet. The operator UI listens on `127.0.0.1:8080`. The standard profiles use eight iDAQ channels at 10 kHz. The C350 counts 100 rising edges per frame for a nominal 100 fps. The browser preview is capped at 30 fps and the recorder saves the full camera stream. [EdgePC network checks](EDGEPC_OPERATIONS.md#check-the-host-after-boot) · [Case 2 profiles](../configs/case2/README.md) · [Camera clock specification](../../C350CameraControl/Docs/ImplementationSpec/FUNCTIONAL_SPEC.md#12-case-2--daq-sample-clock-on-line0)

## Operator approval sequence

```mermaid
sequenceDiagram
    actor Operator
    participant PLC as B&R PLC / HMI
    participant Edge as EdgePC controller and UI
    participant DAQ as iDAQ
    participant Camera as C350
    PLC->>Edge: Write RunRequest = 0 and poll status
    Edge-->>PLC: Ready (1), ClearToMelt = 0
    Operator->>PLC: Request Melt ON
    PLC->>Edge: Write RunRequest = 1 via MGate
    Edge-->>PLC: Waiting for operator (8), clearance 0
    Operator->>Edge: Submit melt details in browser
    Edge->>Edge: Validate request and save melt.json
    Edge-->>PLC: Arming (2), clearance 0
    Edge->>Camera: Arm Line0-driven capture
    Edge->>DAQ: Start buffered analog input
    DAQ-->>Camera: PFP1 sampling clock
    Edge-->>PLC: Recording (3), clearance 1
    Note over Operator,PLC: Physical Start Melting is a separate HMI action
    Operator->>PLC: Request Melt OFF
    PLC->>Edge: Write RunRequest = 0
    Edge-->>PLC: Finalizing (4), clearance 0
    Edge->>DAQ: Stop and drain scans
    Edge->>Camera: Drain and finalize frames
    Edge->>Edge: Finalize run.json and recheck devices
    Edge-->>PLC: Ready (1), clearance 0 after successful checks
```

Status and clearance travel in the PLC's Modbus polls. An incomplete acquisition can latch Fault (5). A missing idle device produces Waiting for devices (7). An OFF request before recording cancels the pending request. [Modbus contract](ImplementationSpec/MODBUS.md) · [Controller functional specification](ImplementationSpec/FUNCTIONAL_SPEC.md)
