# OpenWrt for the Spectrum / Askey SBE1V1K

OpenWrt with hardware offload working on the SBE1V1K: NAT, PPPoE, VLAN and
Wi-Fi traffic is handled by the packet engine (PPE) of the Qualcomm IPQ9570
instead of the CPU.

Most of this is other people's work. This repository collects it for one
router, adds a few fixes and records a tested state. See [Credits](#credits).

> [!NOTE]
> This is a personal test tree. It is not an official OpenWrt release and
> comes with no support or warranty.

## Contents

- [Hardware](#hardware)
- [Test results](#test-results)
- [Install](#install)
- [Turn on hardware offload](#turn-on-hardware-offload)
- [Build](#build)
- [What was added](#what-was-added)
- [Credits](#credits)
- [License](#license)

## Hardware

| Part | Details |
|---|---|
| SoC | Qualcomm IPQ9570 |
| Memory | 2 GB RAM, 8 GB eMMC |
| `wan` | 10G, Realtek RTL8261BE |
| `lan1` | 2.5G, Qualcomm QCA8081 |
| `lan2`, `lan3` | 1G, Qualcomm QCA8075 |
| Wi-Fi 7 | 2.4, 5 and 6 GHz, 4x4 each, three QCN9274-family radios (ath12k) |

Also known as Askey RTQ7300T.

## Test results

Kernel 6.18.66, `wan` linked at 2.5 Gbit/s, 1000/300 Mbit/s fiber line,
December 2026. All rows are with hardware offload on unless noted.

| Test | Result |
|---|---|
| Wired, PPPoE on VLAN 35 | CPU load about 0% during a speed test |
| Same, with offload **off** | 939 Mbit/s down, 304 up, core 0 at 98% |
| 5 GHz Wi-Fi at 160 MHz, PPPoE on VLAN 35 | 1038 Mbit/s down |
| 5 GHz Wi-Fi at 160 MHz, DHCP | 929 Mbit/s down, core 0 at 20-30% |
| PPPoE reconnect | Reconnects, and offload resumes by itself |

Wi-Fi traffic still passes through the CPU once per packet, so some load is
normal there.

**Not tested:** offload on 2.4 and 6 GHz, IPv6 offload, MLO, and running for
many days.

## Install

If the router already runs OpenWrt, flash the `sysupgrade` image as usual.

Coming from the stock firmware is harder. Read these first, and make a full
eMMC backup:

- [The original OpenWrt commit](https://github.com/openwrt/openwrt/commit/31c49dd076)
  describes the installation over serial. It involves shorting an eMMC pin,
  which can damage the bootloader.
- [The OneNAS-space guide](https://github.com/OneNAS-space/Askey_Spectrum_SBE1V1K/blob/main/README_SBE1V1K_en.md)
  describes how to start an OpenWrt initramfs through the stock recovery mode,
  without serial access. It is not part of the tests above.

## Turn on hardware offload

Both options are needed. With only `flow_offloading_hw` set, all traffic
still goes through the CPU.

```sh
uci set firewall.@defaults[0].flow_offloading='1'
uci set firewall.@defaults[0].flow_offloading_hw='1'
uci commit firewall
/etc/init.d/firewall restart
```

To check that it works, start a download and run:

```sh
nft list flowtables                          # should show "flags offload"
head /sys/kernel/debug/ppe/flows             # should list flows with packet counts
```

If something misbehaves, set `flow_offloading_hw` to `0` and restart the
firewall. If that fixes it, the problem is in the offload path.

## Build

Install the
[OpenWrt build requirements](https://openwrt.org/docs/guide-developer/toolchain/install-buildsystem)
first. The `baseline` folder holds what is needed to repeat the tested build:
`feeds.conf` has the exact package feed versions, and `config` has the package
selection.

```sh
git clone -b sbe1v1k https://github.com/LS3434/openwrt-sbe1v1k.git
cd openwrt-sbe1v1k

cp baseline/feeds.conf feeds.conf
./scripts/feeds update -a
./scripts/feeds install -a

cp baseline/config .config
make defconfig
make -j$(nproc)
```

The images end up in `bin/targets/qualcommbe/ipq95xx/`. To change the package
selection, run `make menuconfig` before the last step.

The tag `baseline-2026-12-24` marks the exact source of the tested image.

## What was added

The base is [JiaY-shi/openwrt](https://github.com/JiaY-shi/openwrt), branch
`flint3e-support`, commit
[`88995ee2f1`](https://github.com/JiaY-shi/openwrt/commit/88995ee2f11e1821667b416fa0a6814dd459cc93).
Everything below was added on top of it.

### Ethernet and offload

In [`target/linux/qualcommbe/patches-6.18`](../target/linux/qualcommbe/patches-6.18):

| Patch | What it does | Author |
|---|---|---|
| 0547 | Fixes transmit queues that could stay stopped | Manas Maheshwari ([JiaY-shi PR #11](https://github.com/JiaY-shi/openwrt/pull/11)) |
| 0548 | Spreads transmit interrupts over the CPU cores | Christopher Griffin, rebased |
| 0549 | Corrects the MP5496 regulator supply names | Gabor Juhos |
| 0550 | Keeps the VLAN tag on frames sent to the CPU. Without it, PPPoE on a VLAN cannot log in | Robin L, rebased |
| 0551 | Sets the network header on offloaded Wi-Fi frames. 5 GHz download went from 262 to 929 Mbit/s | This project |
| 0552 | Leaves room for VLAN tags in the port frame limit | Robin L, rebased |
| 0553 | Sets the frame limits when a port is created | Robin L, rebased |
| 0554 | Removes the VLAN tag from offloaded frames going to Wi-Fi | This project |
| 0555 | Counts the PPPoE header in the offload MTU | This project |

### Wi-Fi

In [`package/kernel/mac80211/patches/ath12k`](../package/kernel/mac80211/patches/ath12k):

| Patch | What it does | Source |
|---|---|---|
| 400 | Reads a MAC address per radio from the device tree | OneNAS-space |
| 701 | Accepts firmware memory type 10 | OneNAS-space |
| 907 | Handles empty regulatory events | OneNAS-space, rebased |
| 910 | Limits the WMI endpoints to the number of radios | OneNAS-space |

### Board and build

| Change | Source |
|---|---|
| Device tree: 256 MB CMA area, WAN port LEDs, lower QCA8075 transmit level to avoid receive errors | OneNAS-space |
| [Port LED setup](../target/linux/qualcommbe/ipq95xx/base-files/etc/board.d/01_leds), status LED pattern scripts, and the [RTL826x LED patch (743)](../target/linux/generic/hack-6.18/743-net-phy-realtek-add-rtl826x-led-support.patch) | OneNAS-space |
| [`30-ppe-flowtable`](../target/linux/qualcommbe/ipq95xx/base-files/etc/hotplug.d/net/30-ppe-flowtable): adds Wi-Fi interfaces to the offload table when they come up | JiaY-shi, copied from the `ipq53xx` target |
| PPE and Realtek PHY drivers built as modules. The WAN port did not work with them built in, because its firmware was not available yet | This project |
| Two kernel options set, which otherwise stop the build with a question | This project |

## Credits

Thank you to everyone whose work made this possible.

**Hardware offload**

- **Kenneth Kasilag** ([hurrian](https://github.com/hurrian)) wrote the PPE
  offload itself: bridging, NAT, IPv6, PPPoE, VLAN and the virtual ports used
  for Wi-Fi. It is proposed for OpenWrt in
  [PR #24178](https://github.com/openwrt/openwrt/pull/24178).
- **[JiaY-shi](https://github.com/JiaY-shi)** maintains the branch this tree is
  based on, connected ath12k Wi-Fi to the PPE offload, and made many driver
  and Wi-Fi fixes.
- **Robin L** ([robinleblon](https://github.com/robinleblon)) found and fixed
  the PPPoE over VLAN and frame limit problems, and
  [explained them in detail](https://github.com/openwrt/openwrt/pull/24178#issuecomment-7966646183).
- **Akshay Kakatkar** wrote the offload for DSA ports, the MTU handling of
  offloaded flows and other flow fixes.
- **Manas Maheshwari**, **Christopher Griffin** and **Alex Rau** improved the
  Ethernet transmit path.

**Ethernet drivers and the platform**

- **Luo Jie**, **Lei Wei**, **Suruchi Agarwal** and **Pavithra R** of Qualcomm
  wrote the PPE, PCS and Ethernet DMA drivers that all of this builds on.
- **Christian Marangi** created the `qualcommbe` target in OpenWrt.
- **Alexandru Gagniuc**, **Robert Marko**, **Mantas Pucka**, **Til Kaiser**,
  **Satoshi Ikeuchi**, **Gabor Juhos** and others developed the platform
  further.

**SBE1V1K support**

- **Andrew LaMarche** added the SBE1V1K to OpenWrt, with Kenneth Kasilag as
  co-author.
- **Gael Julien** ([jgm509](https://github.com/jgm509)) added the status LED,
  fan and radio UART support.
- **Jackie Han** ([Jackie264](https://github.com/Jackie264)) fixed booting on
  this router.
- **[OneNAS-space](https://github.com/OneNAS-space/Askey_Spectrum_SBE1V1K)**
  published a tuned SBE1V1K tree, the source of the board, LED and Wi-Fi
  changes listed above.

**This repository**

- **Łukasz Szczur** ([LS3434](https://github.com/LS3434)) put the tree
  together and tested every fix on the real router.
- Patches 0551, 0554 and 0555, the rebasing and the module changes were
  written with **Claude**, an AI model by Anthropic.

And of course the **[OpenWrt](https://openwrt.org)** and **Linux kernel**
developers, including the ath12k team at Qualcomm.

Patches 400, 701, 743, 907 and 910 carry no author name in the tree they came
from, so they are credited to that tree. **If one of them is yours, or if
someone is missing here, please open an issue** and I will correct it.

To see the author of every patch in the tree:

```sh
git grep -h '^From: ' -- 'target/linux/qualcommbe/patches-6.18' \
    'package/kernel/mac80211/patches/ath12k' | sort | uniq -c | sort -rn
```

## License

OpenWrt is licensed under
[GPL-2.0](../COPYING). Patches keep the license of the code they change.
The general OpenWrt README is [here](../README.md).
