# Thunderbolt networking on Linux 7.0

This fork carries three changes to [thunderbolt_net](drivers/net/thunderbolt)
for a Thunderbolt 3 link between Linux and macOS. The receive changes
apply automatically. Direct TCP batching is experimental and **off by
default**.

| Change | Effect |
| --- | --- |
| [Ethernet header length](https://github.com/davelindo/linux-thunderbolt/commit/090f63c3d68e85b21d4ffcb70fb31aa9634366c7) | Restores generic receive offload (GRO) for IPv4 streams with changing IP IDs. |
| [Receive page recycling](https://github.com/davelindo/linux-thunderbolt/commit/2f7224e31ddde1c9a128de300904ee1e3103dcc6) | Reuses DMA mappings and handles failed refills and disconnects. |
| [Peer-specific TCP batching](https://github.com/davelindo/linux-thunderbolt/commit/a501ffab61f17fe095616d064b402ca3e812165d) | Allows one explicitly configured IPv4 endpoint to receive large TCP datagrams. Linux segments other traffic. |

The branch starts at [Linux v7.0](https://github.com/torvalds/linux/tree/v7.0).
The [first commit](https://github.com/davelindo/linux-thunderbolt/commit/fded863ad881f43b24e83871b750701d3456522a)
brings the driver up to the Ubuntu source used for the experiments.
Its `main.c` matches `linux-source-7.0.0` version `7.0.0-44.44` byte for byte.
For general kernel instructions see the [upstream README](README).

## Why the receive changes help

The driver removes a 12-byte Thunderbolt header before handing packets
to GRO. With a 26-byte link header, GRO compared the 14 Ethernet bytes
plus the first 12 bytes of the IP header. Consecutive IPv4 packets with
different IDs failed that comparison. Reserving 12 bytes of headroom
keeps the allocation size and limits the comparison to Ethernet.
Credit for this fix goes to [Shun Li](https://github.com/riverscn/thunderbolt-net-dkms).
Brian James also [submitted it to netdev](https://lists.openwall.net/netdev/2026/11/09/344).

A per-connection page pool keeps the 256-entry receive ring supplied.
It can cache up to 2,048 returned allocations. On the test system with
4 KiB pages, that can retain up to 14 MiB more memory than a 256-entry
cache. A failed refill preserves posted buffers. Disconnect stops polling
and releases partial packets before the pool is destroyed.

## Measurements

The Linux endpoint was an Intel Core i5-7260U with an Alpine Ridge
JHL6340 controller running Ubuntu `7.0.0-44-generic`. The Apple M2 peer
ran macOS 15.7.5. The link reported 20 Gb/s in each direction.
The bridged test also crossed a USB 2.5 GbE adapter on the Mac.

| One TCP stream, received Gb/s | Before | After | Comparison |
| --- | ---: | ---: | --- |
| Ethernet through Mac to Linux, MTU 1500 | 1.589 | 2.283 | Ubuntu driver vs. corrected GRO, 11 s |
| Mac to Linux directly | 10.450 | 16.006 | Corrected GRO vs. GRO with page recycling, 10 s |
| Linux to Mac directly | 10.995 | 13.678 | Batching off vs. on with the same driver, 12 s |

Each row is a separate comparison. The last pair used an 8,154-byte
route MTU, a 768 KiB window and receive packet steering. Both runs had
zero TCP retransmissions. Driver sends per gigabit fell by a factor
of seven. Whole-host busy CPU per Gb/s fell from 0.171 to 0.111 cores
in that pair, with a smaller 14% reduction in another comparison.
Driver sends count calls into the driver. Each call can still produce
multiple Thunderbolt frames.

These are short runs on one setup. The hardware experiments used a
fixed peer in version 1.2. The public 1.3 build takes peer addresses at
module load and has been tested in KVM on both kernels below. Its
throughput has yet to be measured on hardware.

## Build and test without changing the host driver

Run from the repository root on x86-64 Ubuntu with GCC, matching kernel
headers, `CONFIG_USB4_NET=m` and `CONFIG_PAGE_POOL=y`. To build just the
driver in a scratch directory, run

```sh
src=drivers/net/thunderbolt
build=$(mktemp -d)
cp "$src"/Makefile "$src"/main.c "$src"/trace.c "$src"/trace.h "$build/"
make -C "/lib/modules/$(uname -r)/build" M="$build" CC=x86_64-linux-gnu-gcc W=1 modules
modinfo "$build/thunderbolt_net.ko"
```

The [guest tests](drivers/net/thunderbolt/tests) need KVM, QEMU for x86-64,
static BusyBox, cpio, kmod, zstd, util-linux and the Ubuntu kernel images,
headers and modules for each release. They expect page pool statistics
and a zstd-compressed Thunderbolt core module. Run on a test machine.
The script uses root to read the kernel image and starts QEMU as
`nobody` with the `kvm` group, no disks and no network.

```sh
sudo bash drivers/net/thunderbolt/tests/run-guest.sh 7.0.0-44-generic 7.0.0-48-generic
```

Expect `GUEST_PASS` for each release. The guests load and unload the
production module, check invalid and valid settings, and compare both
GRO layouts. A separate test module substitutes in-memory rings for
the controller. It checks 1,024 jumbo receives, page reuse, failed
refills, reconnects, checksums on a 64,870-byte packet split across
16 frames, and software segmentation for a 1,500-byte path.
Never install the test modules on a host.

## Optional direct TCP batching

ThunderboltIP carries pieces of one datagram without the original TCP
maximum segment size. **Only use this feature when the configured peer
terminates the connection and accepts large datagrams.** A bridge,
gateway or redirect can send them on to a link with a smaller MTU.
Keep independent management access when changing a network driver.

The module accepts one tuple for all interfaces. Specify all three
settings at load time or omit all three. For example, after installing
this driver on a test machine with the module unloaded, substitute
the local IPv4 address, destination IPv4 address and destination MAC
for these documentation values.

```sh
sudo modprobe thunderbolt_net direct_src=192.0.2.10 direct_dst=192.0.2.11 direct_mac=02:00:00:00:00:0b
module=/sys/class/net/thunderbolt0/device/driver/module
cat "$module/srcversion"
for param in direct_src direct_dst direct_mac; do
    cat "$module/parameters/$param"
done
ethtool -k thunderbolt0 | grep tx-tcp
```

Use the actual interface name. Verify the three settings and compare
the running source version with `modinfo -F srcversion` on the module
you built. Loading an already active module will leave its settings
unchanged. Only after verifying the driver and endpoint, enable IPv4
TCP batching with `sudo ethtool -K thunderbolt0 tx-tcp-segmentation on`.
Disable it with `sudo ethtool -K thunderbolt0 tx-tcp-segmentation off`.
Leave it disabled if the destination or routing changes. Forwarded
packets, VLANs, tunnels and IPv6 are ineligible.

## Ubuntu kernel updates

The optional [DKMS configuration](drivers/net/thunderbolt/dkms.conf)
builds `thunderbolt-net-gro/1.3` for Ubuntu `7.0.0-*-generic` only when
the original driver has source version `06770F7AEDC4194D31DF348`.
It checks the Ubuntu module or its archived copy in DKMS. Review new
driver revisions before porting the changes. The [initramfs hook](drivers/net/thunderbolt/initramfs-hook)
includes the selected module in the boot image without forcing it to
load early.

For DKMS, use the driver directory as the package source. Install the
hook with mode 0755 under `/etc/initramfs-tools/hooks/thunderbolt-net-gro`
if using initramfs-tools. Follow the distribution's module signing and
boot image procedures. Before rebooting, check `dkms status`,
`modinfo -k "$kernel" -n thunderbolt_net` and the selected module in
`lsinitramfs "/boot/initrd.img-$kernel"`. Keep a working kernel and
independent management access for rollback. To return to the Ubuntu
driver, remove this package with `sudo dkms remove thunderbolt-net-gro/1.3 --all`,
remove its hook and any peer options you added, regenerate the affected
boot images and verify the selected driver again.
