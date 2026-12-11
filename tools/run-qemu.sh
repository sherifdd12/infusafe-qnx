#!/bin/bash
# Boots the QNX 8.0 x86_64 image made by mkqnximage (in $VM, default ~/qnxvm) in the
# background, with user-mode networking:
#   host :8080 -> target :8080 (InfuSafe dashboard)
#   host :2222 -> target :22   (ssh root@localhost -p 2222)
VM=${VM:-$HOME/qnxvm}
cd "$VM" || exit 1
KVM=""
[ -w /dev/kvm ] && KVM="-enable-kvm -cpu host"
[ -z "$KVM" ] && KVM="-cpu max"
qemu-system-x86_64 $KVM -smp 4 -m 1G \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -kernel output/ifs.bin \
  -netdev user,id=net0,hostfwd=tcp::8080-:8080,hostfwd=tcp::2222-:22 \
  -device virtio-net-pci,netdev=net0 \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -pidfile output/qemu.pid -nographic -serial file:output/qemu.out \
  >/dev/null </dev/null 2>output/qemu.err &
echo "QEMU started (pid file $VM/output/qemu.pid, console log $VM/output/qemu.out)"
