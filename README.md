# InfuSafe: a fault-tolerant infusion-pump safety stack on QNX 8.0

InfuSafe is a small, working model of the software inside an infusion pump: the bedside device that pushes medicine into a patient's vein at a set rate.

Infusion pumps have a long history of recalls, many tied to software faults. In 2010 the FDA started its Infusion Pump Improvement Initiative after about 56,000 adverse-event reports in five years. The hard part is not the motor. It is making sure that **the pump stops quickly and safely when something goes wrong**: a blocked line, a free-flow condition, a failed sensor, or a crash in the software itself.

InfuSafe shows how the QNX microkernel makes that guarantee cleaner:

- every part of the pump runs as a **separate, memory-protected process**;
- the parts talk only through **QNX native message passing**;
- a hard real-time **safety controller** checks every sensor sample at 1 kHz and stops the pump within a measured time;
- a **safety link**: if the safety controller dies for any reason, the kernel closes its file descriptor to `/dev/pump`, and the pump driver stops the pump at once, with no polling and no watchdog delay;
- an **interlock**: the pump refuses to start while no safety controller is linked;
- a **drug library** with soft and hard rate limits, enforced inside the pump driver: a rate above the hard limit is refused whoever asks for it, a rate above the soft limit needs a nurse's confirmation;
- a **guardian** restarts any part that crashes or freezes;
- a live **web dashboard** lets you inject faults, crash processes and load the CPU, and watch the system stay safe.

> Status: built for and tested on QNX SDP 8.0, x86_64 target in QEMU.
> Measured results: see [Results](#results).

## Why real-time matters here

An occlusion (blocked line) makes pressure rise every millisecond the pump keeps running. If the safety check is late because a logging task, a UI or a network stack got the CPU first, the patient gets a pressure spike or a delayed alarm.

On QNX the safety chain runs at fixed `SCHED_FIFO` priorities (sensor 60, safety 58, pump driver 56). Nothing below them can delay them. The **CPU stress** button starts a process that saturates every core at priority 15. The dashboard shows that the jitter histogram and the alarm latency stay the same.

## Architecture

```
            1 kHz timer pulse
                  |
   +-----------+  MsgSend(sample)  +-----------+  devctl(ALARM)  +------------------+
   |  sensord  | ----------------> |  safetyd  | --------------> |  pumpd           |
   |  prio 60  |                   |  prio 58  |                 |  resource manager|
   +-----------+                   +-----------+                 |  /dev/pump  p.56 |
         |  devctl(GET) pump state                               +------------------+
         +-------------------------------------------------------------^
   all processes --MsgSendPulse(heartbeat, 100 ms)--> guardian (prio 50)
   dashd (HTTP :8080, prio 18 RR) --> asks everyone, serves the dashboard
```

| Process | Role | QNX features used |
|---|---|---|
| `pumpd` | Pump driver. A resource manager at `/dev/pump`. Always starts **STOPPED** (fail-safe). Stops the pump when the safety link closes. Refuses to start without a linked safety controller. | `resmgr_attach`, iofunc layer, `devctl` (`__DIOF`/`__DIOT`/`__DION`), `io_close_ocb` hook, `read`/`write` handlers |
| `sensord` | Simulated pressure and flow sensor with a physics model. Supports fault injection. | Timer delivering pulses at 1 kHz (`SIGEV_PULSE_INIT`), `name_attach`, `MsgSend`, `TimerTimeout` |
| `safetyd` | Safety controller. Checks every sample and stops the pump on a fault. Holds the safety link. Measures its own latency and jitter. | `MsgReceive`/`MsgReply`, `ClockCycles()`, `SYSPAGE_ENTRY(qtime)`, `TimerTimeout`, a 2 ms watchdog pulse |
| `guardian` | Supervisor. Starts everything, watches heartbeats, restarts crashed or frozen processes, keeps the event log. | `posix_spawn`, `waitpid`, pulses, `name_attach` |
| `dashd` | Dashboard on port 8080. Low priority, never in the safety path. | sockets (`-lsocket`), messages to all services |
| `loadgen` | CPU stress for the demo: 2 busy threads per core at priority 15. | `_syspage_ptr->num_cpu`, `SCHED_RR` |

### Safety rules (checked only while the pump runs)

| Alarm | Trigger |
|---|---|
| Occlusion | pressure above 300 mmHg for 3 samples in a row |
| Free flow | measured flow above max(1.5 x rate, rate + 50 mL/h) for 20 samples |
| Sensor stuck | the exact same pressure value for 250 samples |
| Air in line | one bubble of 50 µL or more at the downstream air detector |
| Sensor lost | no sample for more than 20 ms |
| Safety lost | `safetyd` died: the guardian forces the pump to a safe stop before restarting it |

### Drug library (dose error reduction)

"Smart" pumps carry a library of drugs with a rate range for each one. InfuSafe does the same (`include/druglib.h`, values for illustration only):

| Drug | Concentration | Soft limit | Hard limit |
|---|---|---|---|
| Heparin | 25,000 U / 250 mL | 20 mL/h | 40 mL/h |
| Insulin (regular) | 100 U / 100 mL | 15 mL/h | 25 mL/h |
| Morphine | 1 mg / mL | 5 mL/h | 10 mL/h |
| Norepinephrine | 4 mg / 250 mL | 30 mL/h | 60 mL/h |
| Normal saline 0.9% / basic | | 500 mL/h | 999 mL/h |

The check lives in the pump driver (`dose_check()` in `src/pumpd.c`, `DCMD_PUMP_START_DRUG`), the only process that can move the motor. The dashboard only asks. Above the hard limit the driver returns `EDOM` and logs the refusal; above the soft limit it returns `ERANGE` until the request carries the nurse's confirmation. Because the rule is in the driver, it also holds for a script or for `echo "start 2000" > /dev/pump` in a shell.

### Mapping to medical-device standards

[docs/SAFETY.md](docs/SAFETY.md) maps each hazard to the code that controls it and to IEC 62304, IEC 60601-2-24, IEC 60601-1-8 and ISO 14971, and lists what a real product would still need.

### Recovery

| Failure | What happens |
|---|---|
| `safetyd` crashes | the kernel closes its safety link and `pumpd` stops the pump (`SAFETY_LOST`) before the guardian even sees the death; the guardian also forces a safe stop (second layer), then restarts `safetyd`, which links again |
| `pumpd` crashes | restarted; it comes back **STOPPED**, a nurse must restart the infusion |
| `sensord` crashes | `safetyd` has already raised "sensor lost" (20 ms); `sensord` is restarted |
| any process freezes | no heartbeat for 350 ms: `SIGKILL`, then the same as a crash |
| a process keeps failing | after 5 restarts in 10 s the guardian stops restarting it and leaves the pump safe |

### Design notes

- **Safety link.** `safetyd` marks its open descriptor with `DCMD_PUMP_BIND_SAFETY`. When any process dies, the QNX process manager closes all its descriptors, and each close reaches the resource manager as `io_close_ocb`. So `pumpd` learns about the death of the safety controller from the kernel itself, not from a timeout.
- **No core dumps in the safety chain.** When a process crashes, QNX holds it while the dumper writes its core file, and only then closes its descriptors. We measured that this delays the close by 43 to 61 ms. `pumpd`, `safetyd` and `sensord` set `RLIMIT_CORE` to 0 at start (`no_core_dumps()` in `src/common.c`), so a crash is torn down at once and the safety link closes within about 0.2 ms. The [tutorial](docs/tutorial/TUTORIAL.md) shows this measurement step by step.
- **Bounded waits.** A crashing process is held while its core file is written. Without care, a client blocked on it would stall too. `sensord` and `safetyd` put a 300 µs kernel timeout (`TimerTimeout` with `_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY`) on their status reads from the pump. On a timeout they keep the last known state. Before this fix, crashing `pumpd` put a 26 ms gap into the 1 kHz loop; after it, the loop does not notice.
- **No calls out of handlers.** The pump driver never calls into other processes from inside a resource-manager handler. Events are queued and sent by a separate thread. This avoids a deadlock between the guardian (which uses `devctl` on `/dev/pump`) and the driver.
- **Priority inheritance.** `pumpd` and `safetyd` run their message threads at the priority of the client they serve (QNX message passing does this on its own), so a request from the 1 kHz sensor loop is handled at priority 60 even though the pump driver's base priority is 56.

## Build

Requirements:

| Item | Version |
|---|---|
| QNX SDP | 8.0 (free non-commercial "QNX Everywhere" license) |
| Host | Linux x86_64 (tested on Ubuntu 24.04 in WSL2) |
| Toolchain | `qcc -Vgcc_ntox86_64` (GCC 12, from SDP 8.0) |
| Target | x86_64 QEMU image made with `mkqnximage` |
| Python | 3, only to embed the dashboard page |

```bash
source ~/qnx800/qnxsdp-env.sh
make                      # x86_64, output in build/x86_64/
make ARCH=aarch64le       # Raspberry Pi 4 and other ARM targets
```

## Run on QEMU

Tested with QNX SDP 8.0 on an Ubuntu 24.04 host (WSL2) with QEMU 8.2 and KVM.

1. Build the image (4 CPUs, ssh access with your key):

   ```bash
   source ~/qnx800/qnxsdp-env.sh
   mkdir -p ~/qnxvm && cd ~/qnxvm
   mkqnximage --type=qemu --arch=x86_64 --cpu=4 --ram=1G --hostname=infusafe \
              --ssh-ident=$HOME/.ssh/id_ed25519.pub --noprompt
   ```

2. Boot it with user-mode networking (no bridge or root needed). The script forwards host port 8080 to the dashboard and host port 2222 to ssh:

   ```bash
   VM=~/qnxvm tools/run-qemu.sh
   ```

3. Copy the binaries and start the guardian. It starts everything else:

   ```bash
   scp -P 2222 build/x86_64/{guardian,pumpd,sensord,safetyd,dashd,loadgen} root@localhost:/data/infusafe/
   ssh -p 2222 root@localhost 'cd /data/infusafe && ./guardian'
   ```

4. Open `http://localhost:8080` on the host.

You can also drive the pump from the QNX shell:

```sh
cat /dev/pump                 # state=STOPPED rate_ml_h=0 alarm=none volume_ml=0.00
echo "start 120" > /dev/pump
pidin -f aNp | grep -E 'pumpd|safetyd|sensord'
```

## Demo script

1. **Drug library**: pick Heparin and ask for 60 mL/h: the pump refuses (hard limit 40). Ask for 30 mL/h: it asks the nurse to confirm (soft limit 20).
2. **Start** a basic infusion at 120 mL/h. Pressure and flow settle; volume starts counting.
3. **Occlusion**: pressure climbs; the pump stops with `OCCLUSION`. The dashboard shows the stop latency in microseconds.
4. **Free flow**, **Stuck sensor** and **Air in line**: each one stops the pump with its own alarm.
5. **Crash safetyd** while the pump runs: the guardian forces a safe stop, then restarts the controller.
6. **Freeze sensord** (SIGSTOP): `safetyd` raises "sensor lost" within 20 ms; the guardian kills and restarts `sensord` after 350 ms.
7. **CPU stress ON**: every core at 100%. The jitter histogram and the latency do not move.

## Results

Measured on QNX 8.0 in QEMU/KVM (4 vCPUs) inside WSL2 on a Windows 11 laptop. For each condition: 30 s of infusion (about 45,000 samples at 1 kHz), then 5 occlusion trips and 3 free-flow trips.

"Full CPU load" means `loadgen`: 8 busy threads (2 per CPU) at priority 15, every core at 100%.

| Measurement | Idle | Full CPU load |
|---|---|---|
| Fault detected to pump stopped (8 trips) | 4 – 63 µs | 4 – 12 µs |
| Sample period jitter, median | 32 – 63 µs | 4 – 7 µs |
| Sample period jitter, 99th percentile | under 512 µs | under 512 µs |
| Sample period jitter, 99.9th percentile | under 1 ms | under 2 ms |
| Samples lost or late enough to raise "sensor lost" (>20 ms) | 0 | 0 |

Values are log2 histogram buckets, so they are given as ranges and upper bounds.

The safety chain does its work in microseconds and never misses a sample under full load. The jitter tail comes mostly from the host: the QNX VM runs under KVM, which itself runs inside the WSL2 Hyper-V VM (nested virtualization), and the host can pause a virtual CPU at any time. On real hardware we expect a much tighter tail. Under load the median is lower than idle, because busy virtual CPUs do not go into the slow idle-wakeup path.

Recovery (from the event log, guardian clock):

| Event | Result |
|---|---|
| `safetyd` crashes (SIGSEGV) while infusing | pump stopped by the kernel-closed safety link **27 – 146 µs** after the crash signal (5 runs, measured by the guardian with `ClockCycles()` against the driver's own stop timestamp); the guardian notices the death about 46 ms later on its 50 ms tick and restarts `safetyd` in 1 – 2 ms; the new `safetyd` links again |
| `sensord` frozen (SIGSTOP) while infusing | `safetyd` raises "sensor lost" after 20 ms (stop latency 2 µs); guardian kills and restarts `sensord` after about 390 ms without heartbeats |
| `pumpd` crashes while infusing | restarted in 2 ms, comes back STOPPED; the 1 kHz loop keeps its timing |

## Tutorial

[docs/tutorial/TUTORIAL.md](docs/tutorial/TUTORIAL.md): *Know the instant a client dies: a crash-aware resource manager on QNX 8.0.* It builds a 140-line resource manager from scratch, runs it on QEMU, and measures how fast QNX reports a client's death, including why a crash that writes a core dump is reported hundreds of times later than one that does not.

## Limits

This is a research prototype, not a medical device. It has not been through IEC 62304 or any regulatory process. The sensors are simulated, and the drug limits are illustrative, not clinical guidance. See [docs/SAFETY.md](docs/SAFETY.md) for what a real product would still need.

## License

MIT, see [LICENSE](LICENSE).
