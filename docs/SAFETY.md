# InfuSafe and medical-device safety standards

InfuSafe is a hackathon prototype, **not a medical device**. It has not been
certified against any standard and must never be connected to a patient.

This page shows how its design lines up with the standards that a real
infusion-pump maker works under, so that a reviewer can see which risks each
part of the code answers and what a real product would still need.

## The standards

| Standard | What it covers |
|---|---|
| **IEC 62304** | Software life cycle for medical devices. Software is put in safety class A, B or C by the harm it could cause. Pump control software is class C. |
| **IEC 60601-1** | Basic safety and essential performance of medical electrical equipment. |
| **IEC 60601-2-24** | Particular rules for infusion pumps and controllers: occlusion alarm, free-flow protection, air-in-line detection, delivery accuracy, alarm behaviour. |
| **IEC 60601-1-8** | Alarm systems: priorities, what a high-priority alarm must do. |
| **ISO 14971** | Risk management: find each hazard, control it, check that the control works. |

## Hazards and how InfuSafe controls them

| Hazard (ISO 14971) | Control in InfuSafe | Where | How it is checked |
|---|---|---|---|
| Line blocked, patient gets no drug (occlusion) | Pressure > 300 mmHg for 3 samples stops the pump | `src/safetyd.c` | Live demo; trip 4–63 µs |
| Uncontrolled flow (free flow) | Flow far above the set rate for 20 ms stops the pump | `src/safetyd.c` | Live demo; trip ~6 µs |
| Air reaches the patient | Bubble ≥ 50 µL at the downstream detector stops the pump on the first sample | `src/safetyd.c`, `src/sensord.c` | Live demo; trip ~13 µs |
| Wrong dose programmed (overdose) | Drug library: rate above the **hard limit** is refused; above the **soft limit** needs a nurse's confirmation | `include/druglib.h`, `src/pumpd.c` | Demo; also refused for `echo` into `/dev/pump` |
| Sensor fails silently | No sample for 20 ms, or a reading frozen for 250 ms, stops the pump | `src/safetyd.c` | Demo: freeze / stuck sensor |
| Safety software crashes | Kernel closes the safety controller's link to the driver; the driver stops the pump in `io_close_ocb` | `src/pumpd.c` | Demo; 27–146 µs |
| Safety software hangs | Guardian misses heartbeats for 350 ms, kills and restarts it; the pump stays stopped | `src/guardian.c` | Demo |
| Pump runs with no safety supervision | Interlock: start is refused while no safety controller is linked | `src/pumpd.c` | Test with safetyd down |
| Safety loop starved by other software | `SCHED_FIFO` priorities and priority inheritance; dashboard and load run below the safety chain | `include/infusion.h` | All CPUs at 100%: trips 4–12 µs, 0 samples lost |
| A slow fault report delays recovery | Core dumps off for the safety chain (`RLIMIT_CORE = 0`) | `src/common.c` | Measured: 43–61 ms → ~0.2 ms |

## How the design maps to the standards

**Separation of safety classes (IEC 62304, section 5.3).** The standard lets a
maker put parts of the software in a lower class only if they are separated
from the class C parts. On QNX each process has its own protected address
space, so the separation is enforced by the microkernel, not by convention:

- class C (could cause serious harm): `safetyd`, `pumpd`, `sensord`
- supervision: `guardian`
- class A (cannot cause harm): `dashd`, the web dashboard. It can only *ask*
  the driver to start the pump. The driver applies the drug library and the
  interlock itself.

**Essential performance (IEC 60601-1, IEC 60601-2-24).** The essential
performance of a pump is to deliver the set rate or stop and alarm. InfuSafe
always starts STOPPED, stops on every detected fault, stays stopped after a
restart, and needs a person to start it again.

**Alarms (IEC 60601-1-8).** Every stop raises a high-priority alarm on the
dashboard and in the event log, with a time stamp and the measured latency.
A real pump would add the audible alarm and the escalation rules of the
standard.

**Dose error reduction.** The drug library follows the soft/hard limit model
used by "smart" pumps. The limits in `include/druglib.h` are illustrative
only.

## What a real product would still need

- A full IEC 62304 process: requirements, architecture and detailed design
  documents, unit and integration tests traced to requirements, SOUP list,
  problem resolution, configuration management.
- A certified RTOS variant (QNX OS for Safety) and a hardware watchdog.
- Real sensors and a motor, with two independent channels for the safety
  checks, and verification of delivery accuracy on a test rig.
- Usability engineering (IEC 62366), cybersecurity (IEC 81001-5-1), and EMC
  tests (IEC 60601-1-2).
- A drug library built and approved by a hospital pharmacy.
