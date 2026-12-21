#!/bin/bash
cd ~/pcie-lab

qemu-system-x86_64 \
  -machine q35 \
  -accel kvm \
  -cpu host \
  -smp 1 \
  -m 512M \
  -nographic \
  -device edu \
  -nic user,model=virtio-net-pci \
  -drive file=alpine.qcow2,format=qcow2,if=virtio \
  -virtfs local,path="/home/ubuntu/pcie-lab/share",mount_tag=hostshare,security_model=none,id=hostshare \
  -boot c
