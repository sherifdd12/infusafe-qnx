# Know the instant a client dies: a crash-aware resource manager on QNX 8.0

**What you will build:** a small QNX resource manager, `/dev/lifeline`, that learns within a fraction of a millisecond when any process that opened it exits, gets killed or crashes. There is no heartbeat, no polling and no timeout.

**What you will learn:**

- how a QNX resource manager works (`resmgr_attach`, the dispatch loop, I/O handlers);
- how to keep your own state for every `open()` with a custom OCB;
- how the QNX process manager closes a dead process's descriptors for it, and how to catch that in `io_close_ocb`;
- how to measure the notification time with `ClockCycles()`;
- why a crash that writes a core dump is reported about 50 ms late, and how `RLIMIT_CORE` fixes it.

**Time:** about 45 minutes, most of it the one-time QEMU setup.

**Why it matters:** in a safety system (a medical pump, a robot arm, a vehicle function), one process often has to act when another one dies. On a monolithic OS you usually add a heartbeat and wait for it to time out, which costs tens or hundreds of milliseconds. On QNX every driver is a process and every open file is a connection to that process, so the operating system itself can tell you. This tutorial comes from [InfuSafe](../../README.md), an infusion-pump safety stack where this mechanism stops the pump 27 to 146 µs after its safety controller crashes.

---

## 1. What you need

| Item | Version used here |
|---|---|
| QNX SDP | 8.0, free non-commercial license from [QNX Everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere) |
| Host | Linux x86_64 (Ubuntu 24.04; WSL2 on Windows works) |
| Emulator | QEMU 8.2 with KVM (`sudo apt install qemu-system-x86`) |
| Target | x86_64 QEMU image built with `mkqnximage` |
| Toolchain | `qcc -Vgcc_ntox86_64` (GCC 12.2, part of SDP 8.0) |

Install the SDP with the QNX Software Center. On the command line the baseline ID for the mirror step is `qnx800`, and the package ID for the install step is `com.qnx.qnx800`:

```bash
C=~/qnx/qnxsoftwarecenter/qnxsoftwarecenter_clt
$C -myqnx.user YOU@example.com -myqnx.password '...' -mirrorBaseline qnx800
$C -myqnx.user YOU@example.com -myqnx.password '...' -installBaseline com.qnx.qnx800 -destination ~/qnx800
```

> If the install fails with *"requires 'package; com.qnx.qnx800.target' but it could not be found"*, you mirrored with the package ID (`com.qnx.qnx800`) instead of the baseline ID (`qnx800`). The server then sends only the top-level entries. Mirror again with `qnx800`.

Then, in every new shell:

```bash
source ~/qnx800/qnxsdp-env.sh
```

## 2. Make and boot a QNX 8.0 image

`mkqnximage` builds a bootable disk image. Give it your ssh public key so you can log in as root:

```bash
test -f ~/.ssh/id_ed25519 || ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519
mkdir -p ~/qnxvm && cd ~/qnxvm
mkqnximage --type=qemu --arch=x86_64 --cpu=4 --ram=1G --hostname=lifeline \
           --ssh-ident=$HOME/.ssh/id_ed25519.pub --noprompt
```

`mkqnximage --run` would start QEMU on a network bridge, which needs root setup on the host. User-mode networking is simpler. It forwards host port 2222 to the target's ssh:

```bash
cd ~/qnxvm
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 1G \
  -drive file=output/disk-qemu.vmdk,if=ide -kernel output/ifs.bin \
  -netdev user,id=net0,hostfwd=tcp::2222-:22 -device virtio-net-pci,netdev=net0 \
  -nographic -serial mon:stdio
```

Wait for `Startup complete`, then from a second terminal:

```bash
ssh -p 2222 root@localhost uname -a
# QNX lifeline 8.0.0 ... x86pc x86_64
```

If `/dev/kvm` is not writable, add yourself to the `kvm` group or drop `-enable-kvm -cpu host` (it will be slower).

## 3. The idea in one picture

```
  victim (client)                    procnto (kernel + process manager)        lifeline (resource manager)
  ---------------                    ----------------------------------        ---------------------------
  fd = open("/dev/lifeline")  ---->  path lookup, connect  --------------->    io_open: new OCB for this open
  write(fd, "arm")            ---------------------------------------------->  io_write: mark OCB armed
  ... crashes (SIGSEGV) ...
                                     tears down the process,
                                     closes every fd it held  ------------->   io_close_ocb: "pid N is gone"
```

On QNX an open file descriptor is a connection to the server process that owns the path. When a process ends for *any* reason, the process manager closes its connections, and each server gets a close message for each one. The server does not have to trust the client to say goodbye.

## 4. A per-open state block (custom OCB)

The iofunc library creates one **OCB** (open control block) for every `open()`. We want to store a few fields of our own in it, so we wrap the standard OCB. It must be the first member:

```c
typedef struct {
    iofunc_ocb_t base;      /* must be first */
    int          armed;
    pid_t        pid;
    uint64_t     t_cycles;  /* last timestamp the client sent */
} lifeline_ocb_t;
```

We give the library our own allocator. The library finds it through a mount structure attached to the device's attribute:

```c
static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *a)
{
    lifeline_ocb_t *o = calloc(1, sizeof *o);
    if (o != NULL) {
        o->pid = ctp->info.pid;   /* who opened us */
    }
    return (IOFUNC_OCB_T *)o;
}

/* in main(): */
ocb_funcs.nfuncs     = _IOFUNC_NFUNCS;
ocb_funcs.ocb_calloc = ocb_calloc;
ocb_funcs.ocb_free   = ocb_free;
ll_mount.funcs       = &ocb_funcs;
iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
attr.mount = &ll_mount;
```

`ctp->info.pid` is filled in by the kernel from the message itself, so a client cannot lie about who it is.

> Do not name the mount variable `mount`: `<sys/iofunc.h>` pulls in `<sys/mount.h>`, which declares a `mount()` function.

## 5. Arming: the write handler

A client "arms" its lifeline by writing `arm`. It can also write `t <cycles>`, a timestamp we will use to measure the notification time:

```c
static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    lifeline_ocb_t *o = (lifeline_ocb_t *)ocb;
    char buf[64];
    size_t n;
    int status;

    if ((status = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK) {
        return status;
    }
    n = _IO_WRITE_GET_NBYTES(msg);
    if (n >= sizeof buf) {
        n = sizeof buf - 1;
    }
    if (resmgr_msgget(ctp, buf, n, sizeof msg->i) == -1) {   /* data follows the header */
        return errno;
    }
    buf[n] = '\0';

    if (strncmp(buf, "arm", 3) == 0) {
        o->armed = 1;
    } else if (buf[0] == 't') {
        o->t_cycles = strtoull(buf + 1, NULL, 10);
    }
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
}
```

## 6. The heart of it: `io_close_ocb`

Every close of an OCB reaches this handler: an explicit `close()`, `exit()`, or the process manager cleaning up after a crash or `SIGKILL`.

```c
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    lifeline_ocb_t *o = (lifeline_ocb_t *)ocb;

    if (o->armed) {
        if (o->t_cycles != 0) {
            uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
            uint64_t dt  = ClockCycles() - o->t_cycles;
            printf("lifeline: pid %d is gone, noticed %llu us after its last message\n",
                   o->pid, (unsigned long long)(dt * 1000000ULL / cps));
        } else {
            printf("lifeline: pid %d is gone\n", o->pid);
        }
        /* A real system acts here: stop a motor, release a lock, fail over... */
    }
    return iofunc_close_ocb_default(ctp, reserved, ocb);   /* frees the OCB */
}
```

`ClockCycles()` is a free-running cycle counter that is the same across processes on one machine. `SYSPAGE_ENTRY(qtime)->cycles_per_sec` converts it to time. That lets the server compare its own clock with a timestamp the client wrote.

Register the handlers and attach the path:

```c
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
io_funcs.write     = io_write;
io_funcs.close_ocb = io_close_ocb;
resmgr_attach(dpp, NULL, "/dev/lifeline", _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr);
```

The full server is [lifeline.c](lifeline.c) (140 lines). The test client is [victim.c](victim.c): it opens the device, arms it, writes a timestamp, then crashes, kills itself or exits:

```c
snprintf(buf, sizeof buf, "t %llu", (unsigned long long)ClockCycles());
write(fd, buf, strlen(buf));
*(volatile int *)0 = 1;   /* crash */
```

## 7. Build, copy, run

On the host:

```bash
source ~/qnx800/qnxsdp-env.sh
qcc -Vgcc_ntox86_64 -Wall -O2 lifeline.c -o lifeline
qcc -Vgcc_ntox86_64 -Wall -O2 victim.c   -o victim
scp -P 2222 lifeline victim root@localhost:/data/
```

On the target (`ssh -p 2222 root@localhost`):

```sh
cd /data
./lifeline &
./victim crash
./victim kill
./victim exit
```

Output from our run (QNX 8.0 in QEMU/KVM):

```
victim 3883033: armed, now going to crash
Memory fault (core dumped)
lifeline: pid 3883033 is gone, noticed 43313 us after its last message
victim 3891225: armed, now going to kill
Killed
lifeline: pid 3891225 is gone, noticed 151 us after its last message
victim 3899417: armed, now going to exit
lifeline: pid 3899417 is gone, noticed 364 us after its last message
```

The server learned about each death without any timer. But look at the crash: **43 ms**, while `SIGKILL` took **0.15 ms**.

## 8. Why the crash is slow, and the fix

`Memory fault (core dumped)` is the clue. When a process faults, QNX does not destroy it at once. It hands it to the `dumper` service, which writes a core file for post-mortem debugging. The process, and every descriptor it holds, stays alive until the dump is done. Only then does the close reach our server. A second crash in our test took 61 ms.

For a process whose death must be acted on fast, turn core dumps off for that process. `RLIMIT_CORE = 0` tells QNX not to dump it:

```c
#include <sys/resource.h>

struct rlimit rl = { 0, 0 };
setrlimit(RLIMIT_CORE, &rl);   /* call early in main() */
```

Or try it from the shell first:

```sh
sh -c 'ulimit -c 0; ./victim crash'
```

```
Memory fault
lifeline: pid 4014108 is gone, noticed 137 us after its last message
```

That is **137 µs instead of 43 ms**. Keep core dumps for processes where the delay does not matter, so you can still debug them.

| How the client ended | Time until the server knew |
|---|---|
| crash (SIGSEGV), core dump on | 43 – 61 ms |
| crash (SIGSEGV), `RLIMIT_CORE = 0` | 137 – 254 µs |
| `SIGKILL` | 151 µs |
| normal `exit()` | 364 µs |

*Measured on QNX 8.0 in QEMU/KVM inside WSL2 (nested virtualization). Expect lower numbers on real hardware.*

## 9. Use it in a real system

In [InfuSafe](../../README.md) the pump driver is a resource manager at `/dev/pump`. The safety controller opens it and marks its descriptor as the safety link with a `devctl`:

```c
devctl(pump_fd, DCMD_PUMP_BIND_SAFETY, NULL, 0, NULL);
```

The driver's `io_close_ocb` checks whether the closing OCB is the safety link. If it is and the pump is running, it stops the pump. The safety controller runs with `RLIMIT_CORE = 0`. The result: crash the safety controller in the middle of an infusion, and the pump stops 27 to 146 µs later, about 46 ms before the supervisor even notices the crash.

Two more things the project learned:

- **Do not block on a dying server.** Clients that call into a process that is crashing can stall until it is gone. Put a kernel timeout on such calls with `TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL)` right before the `MsgSend()` or `devctl()`.
- **Do not call out from a handler.** A resource-manager handler that sends a message to a process that may itself be waiting on this resource manager can deadlock. Queue the work and do it from another thread.

## 10. Recap

- A QNX file descriptor is a live connection to a server process.
- The process manager closes all connections of a process that ends, for any reason, and the server sees each one in `io_close_ocb`.
- A custom OCB gives you per-open state, including the client's PID from the kernel.
- `ClockCycles()` and the system page let two processes measure an interval on one clock.
- A core dump holds a crashed process for tens of milliseconds. Set `RLIMIT_CORE` to 0 for processes whose death must be handled fast.

Source code for this tutorial: [lifeline.c](lifeline.c), [victim.c](victim.c). License: MIT.
