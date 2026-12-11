# Devpost submission: InfuSafe

**Project name:** InfuSafe

**Tagline (short):** An infusion-pump safety stack on QNX 8.0 that stops the pump within microseconds of a fault, even when its own safety controller crashes.

**Category:** Robotics & Medical

**Bonus prizes:** Best Codelab/Tutorial (URL below). Also fits Best Use of QNX-specific Technologies.

**Repository:** https://github.com/sherifdd12/infusafe-qnx

**Tutorial URL:** https://github.com/sherifdd12/infusafe-qnx/blob/main/docs/tutorial/TUTORIAL.md

**Video:** (YouTube link)

**Built with:** qnx, qnx-sdp-8.0, c, qemu, resource-manager, message-passing, posix, html, javascript

---

## Inspiration

Infusion pumps push medicine straight into a patient's vein. They are common in every hospital, and they have a long record of recalls, many tied to software. In 2010 the FDA started its Infusion Pump Improvement Initiative after about 56,000 adverse-event reports in five years.

The hard part is not moving the motor. It is stopping it, quickly and every time, when something is wrong: a blocked line, medicine running too fast, a dead sensor, or a crash in the software itself. We wanted to show how a microkernel turns that requirement from "hope the watchdog fires" into a property of the operating system.

## What it does

InfuSafe is a working model of the software inside a pump, running on QNX 8.0:

- A **pump driver** is a QNX resource manager at `/dev/pump`. You can `cat` it, `echo "start 120"` into it, or control it with `devctl`. It always starts STOPPED (fail-safe).
- A **sensor** process samples pressure and flow every millisecond (1 kHz timer pulses) and sends each sample to the safety controller by QNX message passing.
- A **safety controller** checks every sample: occlusion, free flow, air in line, stuck sensor and sensor loss. On a fault it stops the pump and measures how long that took with `ClockCycles()`.
- A **safety link**: the safety controller's open file descriptor to `/dev/pump` is marked as its link. If the controller dies for any reason, the QNX process manager closes that descriptor, and the driver stops the pump in its `io_close_ocb` handler. No timeout, no polling.
- An **interlock**: the pump refuses to start while no safety controller is linked.
- A **drug library** with soft and hard rate limits per drug, enforced inside the pump driver itself. Above the hard limit the pump refuses to run, whoever asks: the dashboard, a script, or `echo` into `/dev/pump`. Above the soft limit the nurse must confirm the order.
- **Air-in-line detection**: one bubble of 50 µL at the downstream detector stops the pump on the first sample.
- A **guardian** starts everything, watches heartbeat pulses, and restarts any process that crashes or freezes.
- A **live dashboard** (served by a low-priority process on QNX) shows pressure, flow, alarms, a latency and jitter histogram, the process table and an event log. You can inject faults, crash or freeze any process, and load every CPU to 100%.

Measured on QNX 8.0 in QEMU/KVM:

| What | Result |
|---|---|
| Fault detected → pump stopped | 4 – 63 µs |
| Same, with every CPU at 100% | 4 – 12 µs |
| Safety controller crashed → pump stopped (safety link) | 27 – 146 µs |
| Crashed or frozen process restarted | 1 – 3 ms |
| Air bubble detected → pump stopped | 6 – 13 µs |
| Samples lost under full CPU load | 0 |

## How we built it

Six C processes, built with `qcc -Vgcc_ntox86_64` from QNX SDP 8.0 and run on an x86_64 QEMU image made with `mkqnximage`.

QNX features used, and where to find them:

| Feature | File |
|---|---|
| Resource manager, iofunc layer, custom `devctl` (`__DIOF`/`__DIOT`/`__DION`), `io_close_ocb` | `src/pumpd.c` |
| Native message passing: `name_attach`, `name_open`, `MsgSend`, `MsgReceive`, `MsgReply`, `MsgError` | `src/safetyd.c`, `src/sensord.c`, `src/guardian.c`, `src/dashd.c` |
| Timers delivering pulses (`SIGEV_PULSE_INIT`), `MsgSendPulse` heartbeats | `src/sensord.c`, `src/safetyd.c`, `src/common.c` |
| `TimerTimeout` with `_NTO_TIMEOUT_SEND`/`_NTO_TIMEOUT_REPLY` | `src/sensord.c`, `src/safetyd.c` |
| `ClockCycles()` and `SYSPAGE_ENTRY(qtime)` for µs timing | `src/safetyd.c`, `src/common.c`, `src/guardian.c` |
| `SCHED_FIFO` priorities and priority inheritance through messages | `include/infusion.h`, `src/common.c` |
| `posix_spawn`, `waitpid`, `_syspage_ptr->num_cpu` | `src/guardian.c`, `src/loadgen.c` |
| `RLIMIT_CORE = 0` for the safety chain | `src/common.c` |
| Drug library check in the driver (`DCMD_PUMP_START_DRUG`, `EDOM`/`ERANGE`) | `include/druglib.h`, `src/pumpd.c` |

## Challenges we ran into

- **A crash is slow to report by default.** We measured that when a process crashes, QNX holds it for 43–61 ms while the dumper writes its core file, and only then closes its descriptors. With core dumps turned off for the safety chain, the close arrives within about 0.2 ms. That finding became our tutorial.
- **A dying driver stalled the 1 kHz loop.** Crashing the pump driver put a 26 ms gap in the sensor loop, because clients were blocked on it during its core dump. A 300 µs kernel timeout on those calls (`TimerTimeout`) removed it completely.
- **Deadlock risk.** The guardian talks to `/dev/pump`, and the pump driver logs events to the guardian. Calling out from inside a resource-manager handler could deadlock, so the driver queues its events and sends them from a separate thread.
- **A supervisor bug.** Our first guardian killed every freshly restarted process at once: an unsigned underflow in the heartbeat check. The live test caught it.

## Accomplishments that we're proud of

- The pump stops 27–146 µs after its safety controller is crashed, measured on one clock, about 46 ms before the supervisor even notices.
- Full CPU load does not hurt the safety chain: trips stay at 4–12 µs and no sample is lost.
- Every scenario in the video is live on QNX 8.0. Nothing is mocked.
- A step-by-step tutorial that anyone can follow on a free QNX license.
- A hazard table that maps every safety control to its code and to IEC 62304, IEC 60601-2-24 and ISO 14971 ([docs/SAFETY.md](https://github.com/sherifdd12/infusafe-qnx/blob/main/docs/SAFETY.md)).

## What we learned

On QNX a file descriptor is a live connection to a server process, so "is my peer alive?" is a question the OS answers for you. Fault isolation is only half of fault tolerance. The other half is noticing the fault fast, and that has details such as core dumps and blocked clients that you only find by measuring.

## What's next for InfuSafe

- Run on a Raspberry Pi 4 (`make ARCH=aarch64le`) with a real pressure sensor and a stepper motor.
- Use QNX security policies (secpol) so only the safety controller may send `DCMD_PUMP_ALARM`.
- Use adaptive partitioning to guarantee CPU budget for the safety chain.
- Bolus doses and a volume-to-be-infused limit in the drug library.

---

## Build and run (also in README)

- QNX SDP 8.0, toolchain `qcc -Vgcc_ntox86_64` (GCC 12.2)
- Target: x86_64 QEMU image from `mkqnximage`
- `source ~/qnx800/qnxsdp-env.sh && make`, copy `build/x86_64/*` to the target, run `./guardian`, open port 8080.
