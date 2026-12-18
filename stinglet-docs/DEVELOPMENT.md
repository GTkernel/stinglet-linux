# Building and testing the kernel on CloudLab

This kernel adds `memory.max_per_node` to cgroup v2, which caps how much memory
a cgroup can use on each NUMA node.

## Node

Use one bare-metal c220g5 or c240g5 node (both have two NUMA nodes) running Ubuntu
22.04. Run the commands below on the node, in order.

## Build and install

```bash
sudo apt-get update
sudo apt-get install -y git build-essential flex bison libssl-dev libelf-dev bc rsync

BRANCH=fg-cgroups-v6.18   # the branch this file is on
git clone --depth 1 -b $BRANCH https://github.com/GTkernel/stinglet-linux.git
cd stinglet-linux

cp /boot/config-$(uname -r) .config
make olddefconfig
make localmodconfig

# Debug info and signing keys only slow the build down or need keys that are not here.
scripts/config -e MEMCG -e CPUSETS -e NUMA -e USERFAULTFD \
    -d DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT -d DEBUG_INFO_DWARF5 -e DEBUG_INFO_NONE -d DEBUG_INFO_BTF \
    --set-str SYSTEM_TRUSTED_KEYS "" --set-str SYSTEM_REVOCATION_KEYS "" \
    -d LOCALVERSION_AUTO --set-str LOCALVERSION -stinglet
make olddefconfig

make -j$(nproc)
sudo make -j$(nproc) modules_install INSTALL_MOD_STRIP=1
sudo make install
```

`localmodconfig` keeps only the modules loaded at the time it runs, which makes
the build much faster. Anything else that will be needed, such as `overlay` or
the bridge and nftables modules for containers, has to be loaded first or
enabled with `scripts/config -m`.

## Boot

Keep the stock kernel as the default and boot the new one once. If it does not
come up, power cycling the node from the CloudLab page returns to the stock
kernel.

In `/etc/default/grub`, set the default entry to the saved one:

```
GRUB_DEFAULT=saved
```

Then update GRUB, pick the kernels and reboot:

```bash
sudo update-grub
sudo grub-set-default "Advanced options for Ubuntu>Ubuntu, with Linux $(uname -r)"
sudo grub-reboot "Advanced options for Ubuntu>Ubuntu, with Linux $(make -s kernelrelease)"
sudo reboot
```

After reconnecting, `uname -r` should contain `-stinglet`.

## Try `memory.max_per_node`

The limit is written as `<node> <bytes>`. Suffixes such as `M` and `G` work, and
`<node> max` removes the limit. Reading the file lists the nodes that have a
limit. It is only enforced once a child cpuset exists, so enable both controllers. This
gives a cgroup 256 MiB on node 0, moves the current shell into it, and writes
400 MiB:

```bash
cg=/sys/fs/cgroup/demo
echo "+cpuset +memory" | sudo tee /sys/fs/cgroup/cgroup.subtree_control
sudo mkdir $cg
cat /sys/devices/system/node/node0/cpulist | sudo tee $cg/cpuset.cpus
echo "0 256M" | sudo tee $cg/memory.max_per_node

echo $$ | sudo tee $cg/cgroup.procs
dd if=/dev/zero of=/dev/shm/demo bs=1M count=400
grep -E "^(anon|shmem) " $cg/memory.numa_stat
```

The counts are in bytes. `shmem` should show no more than 268435456 (256 MiB) on
`N0` and the rest on `N1`. Move the shell back out and clean up with:

```bash
echo $$ | sudo tee /sys/fs/cgroup/cgroup.procs
sudo rm /dev/shm/demo
sudo rmdir $cg
```

## Run the selftest

From the source directory (`stinglet-linux`):

```bash
make headers
make -C tools/testing/selftests/cgroup $PWD/tools/testing/selftests/cgroup/test_memcg_node_limit
sudo tools/testing/selftests/cgroup/test_memcg_node_limit
```

Every case should pass. Run it after any change to the memory controller or the
page allocator.

## Fake a CXL node

A CloudLab node has no CXL memory. Node 1 can stand in for it: no CPUs, and
all of its memory in `ZONE_MOVABLE`, which is how hot-plugged CXL memory comes
up. The `fake_movable_node=1` boot option does the second part. In
`/etc/default/grub`, add it to the `GRUB_CMDLINE_LINUX_DEFAULT` line (leave
`GRUB_CMDLINE_LINUX`, which CloudLab fills in, alone):

```
GRUB_CMDLINE_LINUX_DEFAULT="fake_movable_node=1"
```

Then apply it and reboot:

```bash
sudo update-grub
sudo reboot
```

After the reboot, turn off swap and the CPUs of node 1:

```bash
sudo swapoff -a
echo 0 | sudo tee /sys/devices/system/node/node1/cpu[0-9]*/online
```

The selftest above then also runs the steering case, which skips when node 1
is not movable-only. To go back to a normal boot, set the line in
`/etc/default/grub` back to `GRUB_CMDLINE_LINUX_DEFAULT=""`, then run
`sudo update-grub` and `sudo reboot`.

The option is for testing only. Leave it out on a node with real CXL memory.
