# OpenWrt for the Spectrum / Askey SBE1V1K

> [!IMPORTANT]
> You are on the `ipq53xx` branch. It is for these routers:
>
> | Router | Read this |
> |---|---|
> | Mercusys MR47BE v2, Cudy WR11000, Xiaomi BE6500 and other **IPQ53xx** routers | **[README for IPQ53xx](IPQ53XX.md)** |
> | Spectrum / Askey SBE1V1K | The text below, and the [`wifi-offload`](https://github.com/LS3434/openwrt-sbe1v1k/tree/wifi-offload) branch |

OpenWrt with hardware offload working on the SBE1V1K: NAT, PPPoE, VLAN and
Wi-Fi traffic is handled by the packet engine (PPE) of the Qualcomm IPQ9570
instead of the CPU. That includes Direct Switch, where packets move between the
PPE and the Wi-Fi chips without the CPU touching them. A phone gets the full
1040 Mbit/s of a PPPoE line while the CPU stays almost idle.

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
- [Direct Switch](#direct-switch)
- [Build](#build)
- [What was added](#what-was-added)
- [Findings](#findings)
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

Kernel 6.18.66, December 2026, on a 1000/300 Mbit/s fiber line. Hardware
offload is on unless noted. Speeds are downloads.

**Over PPPoE on VLAN 35**, `wan` linked at 2.5 Gbit/s:

| Test | Result |
|---|---|
| Wired | CPU load about 0% |
| Wired, with offload **off** | 939 Mbit/s, core 0 at 98% |
| 6 GHz Wi-Fi, Direct Switch | 1039 Mbit/s |
| 5 GHz Wi-Fi, Direct Switch | 1039 Mbit/s, CPU load 4.3% |
| 6 GHz Wi-Fi, without Direct Switch | 1040 Mbit/s |
| After a PPPoE reconnect | 1039 Mbit/s on Wi-Fi, 941 down and 304 up on a wired 1G port |

**What Direct Switch saves**, over DHCP with `wan` linked at 1 Gbit/s, one
phone on 6 GHz:

| | Without | With |
|---|---|---|
| Download | 940 Mbit/s | 925 Mbit/s |
| CPU load | 33.2% | 5.1% |

**Other Direct Switch tests:**

| Test | Result |
|---|---|
| 2.4 GHz | 228 Mbit/s |
| 5 and 6 GHz at the same time, one phone each | 439 + 523 Mbit/s |
| Same, on one multi-link (MLO) network | 342 + 554 Mbit/s |
| A phone changing from 6 to 5 GHz during a video | No interruption |
| Stopping one radio during a speed test on another | 926 Mbit/s, not affected |
| 11 hours with light use | No faults, no lost buffers |

CPU load is the sum of all four cores, where 100% is one full core. The core
clock was not fixed, so compare the values roughly. The phones are Wi-Fi 6E
(160 MHz) and Wi-Fi 5 (80 MHz).

**Not tested:** IPv6 offload, Wi-Fi 7 clients using several links at once,
long heavy load, and many clients.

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

## Direct Switch

With ordinary offload, the CPU still handles every packet to and from Wi-Fi
once. With Direct Switch, the PPE and the Wi-Fi chip share their rings, and the
CPU only passes on indices and buffers.

It is **on by default** for all three bands and needs hardware offload to be
on. It is experimental, so there is a switch. The setting applies to clients
that connect afterwards:

```sh
echo 0 > /sys/module/ath12k_wifi7/parameters/ppe_ds_band      # off
echo 5,6 > /sys/module/ath12k_wifi7/parameters/ppe_ds_band    # only 5 and 6 GHz
echo all > /sys/module/ath12k_wifi7/parameters/ppe_ds_band    # all bands
wifi down; sleep 3; wifi up
```

A reboot turns it back on. To keep it off, add the first line to
`/etc/rc.local`.

To see whether it is used:

```sh
dmesg | grep -i "direct switch active"           # one line per client that connects
cat /sys/kernel/debug/ppe/direct_switch          # PPE side, one node per radio
cat /sys/kernel/debug/ath12k/*/direct_switch     # Wi-Fi side
```

`faulted` and `bad_cookie` should be 0. `refill_fail` may grow: it counts how
often packets had to wait for a slower client, not lost packets.

Limits:

- Wi-Fi 7 clients that use several links at once (MLO) still get hardware NAT,
  but the CPU passes their packets to the Wi-Fi chip. On an ordinary network,
  Wi-Fi 7 clients should use Direct Switch like any other (not tested).
  
- `iw` does not see this traffic. It can show a receive rate of 6 Mbit/s and
  too few failed frames.

## Build

Install the
[OpenWrt build requirements](https://openwrt.org/docs/guide-developer/toolchain/install-buildsystem)
first. The `baseline` folder holds what is needed to repeat the tested build:
`feeds.conf` has the exact package feed versions, and `config` has the package
selection.

```sh
git clone https://github.com/LS3434/openwrt-sbe1v1k.git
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

These tags mark tested states:

| Tag | State |
|---|---|
| `tested-2026-12-25` | Everything described here |
| `direct-switch-2026-12-25` | Direct Switch, off by default |
| `baseline-2026-12-24` | Hardware offload without Direct Switch |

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
| 0556 | Direct Switch on IPQ9574, for three radios | This project |
| 0557 | Reports once if a frame for Wi-Fi still has a VLAN tag | This project |
| 0558 | Removes VLAN tags in hardware on the way to Wi-Fi | This project |
| 0559 | Gives each radio of an MLO network its own virtual port | This project |

### Wi-Fi

In [`package/kernel/mac80211/patches/ath12k`](../package/kernel/mac80211/patches/ath12k):

| Patch | What it does | Source |
|---|---|---|
| 400 | Reads a MAC address per radio from the device tree | OneNAS-space |
| 701 | Accepts firmware memory type 10 | OneNAS-space |
| 907 | Handles empty regulatory events | OneNAS-space, rebased |
| 910 | Limits the WMI endpoints to the number of radios | OneNAS-space |
| 911 | Selects the band that uses Direct Switch | This project |
| 912 | Allows Direct Switch on several bands at once | This project |
| 913 | Uses Direct Switch on MLO networks | This project |
| 914 | Turns Direct Switch on by default | This project |

Direct Switch itself was already in the base tree, for IPQ5332. The patches
above bring it to this chip and to more than one radio.

### Pending upstream fixes

| Patch | What it does | Source |
|---|---|---|
| ath12k 111 | Keeps the 6 GHz transmit power after a channel or name change | Christopher Griffin, from [PR #27875](https://github.com/openwrt/openwrt/pull/27875) by Satoshi Ikeuchi |
| ath12k 915 | Corrects the counters for repeated and failed frames | Christopher Griffin, [PR #27873](https://github.com/openwrt/openwrt/pull/27873), rebased |
| [iwinfo 101, 102](../package/network/utils/iwinfo/patches) | Corrects the list of transmit power levels in LuCI | Yanghan Ye and Tobias Bläser, [iwinfo PR #41](https://github.com/openwrt/iwinfo/pull/41) |

These can be dropped once they are merged in OpenWrt. The 6 GHz power fix was
not tested separately on this router.

### Board and build

| Change | Source |
|---|---|
| Device tree: 256 MB CMA area, WAN port LEDs, lower QCA8075 transmit level to avoid receive errors | OneNAS-space |
| [Port LED setup](../target/linux/qualcommbe/ipq95xx/base-files/etc/board.d/01_leds), status LED pattern scripts, and the [RTL826x LED patch (743)](../target/linux/generic/hack-6.18/743-net-phy-realtek-add-rtl826x-led-support.patch) | OneNAS-space |
| [`30-ppe-flowtable`](../target/linux/qualcommbe/ipq95xx/base-files/etc/hotplug.d/net/30-ppe-flowtable): adds Wi-Fi interfaces to the offload table when they come up | JiaY-shi, copied from the `ipq53xx` target |
| PPE and Realtek PHY drivers built as modules. The WAN port did not work with them built in, because its firmware was not available yet | This project |
| Two kernel options set, which otherwise stop the build with a question | This project |

## Findings

Notes for anyone working on this chip or on a similar router.

**Offload**

- **Wi-Fi download was slow because of a missing network header.** Offloaded
  frames reached the Wi-Fi driver without it. Setting it (0551) raised 5 GHz
  from 262 to 929 Mbit/s. This is
  [reported on PR #24178](https://github.com/openwrt/openwrt/pull/24178#issuecomment-8036764145).
- **PPPoE on a VLAN needs the tag in one place and not in another.** The CPU
  needs it for the PPPoE login, and Wi-Fi clients must not get it. Each virtual
  port has its own VLAN setting on the way out. It read `d0000000` before the
  driver changed it, which means "leave tags as they are". 0558 sets it to
  "remove".
- **The WAN driver has to be a module.** Built in, it starts before the
  firmware of the Realtek PHY is available.

**Direct Switch**

- **IPQ9574 can do it like IPQ5332.** EDMA rings 1 to 3 and queues 32 to 55 are
  not used by the CPU path, which is enough for three radios.
- **Starting it changed a routing setting on all radios,** and stopping it
  restored all of them. Only multi-link clients need that. Changing just the
  radio in question lets several radios use it independently (912).
- **An MLO network has one net device but several radios.** One virtual port can
  only lead to one radio, so each radio needs its own, chosen by the address of
  the client (0559). They have to share one L3 interface, or uploads do not
  match their flows.
- **ath12k records a primary link only for multi-link clients.** For all others
  it stays 0, which here is the 6 GHz radio.

**Wi-Fi setup**

- **Set the country code on every radio.** Without it, hostapd refuses to start
  an MLO network, with `Invalid country_code '00'` in the log.
- **Use channel 5, 21, 37, 53, 69 or 85 on 6 GHz.** Phones usually scan only
  these. On channel 41, the test phone did not see the network at all.
- **5 GHz at 160 MHz starts about a minute late** on channel 36, because of the
  radar check.

## Credits

Thank you to everyone whose work made this possible.

**Hardware offload**

- **Kenneth Kasilag** ([hurrian](https://github.com/hurrian)) wrote the PPE
  offload itself: bridging, NAT, IPv6, PPPoE, VLAN and the virtual ports used
  for Wi-Fi. It is proposed for OpenWrt in
  [PR #24178](https://github.com/openwrt/openwrt/pull/24178).
- **[JiaY-shi](https://github.com/JiaY-shi)** maintains the branch this tree is
  based on, connected ath12k Wi-Fi to the PPE offload, **wrote the Direct
  Switch support** for IPQ5332 that this tree extends, and made many driver and
  Wi-Fi fixes.
- **Robin L** ([robinleblon](https://github.com/robinleblon)) found and fixed
  the PPPoE over VLAN and frame limit problems, and
  [explained them in detail](https://github.com/openwrt/openwrt/pull/24178#issuecomment-7966646183).
- **Akshay Kakatkar** wrote the offload for DSA ports, the MTU handling of
  offloaded flows and other flow fixes.
- **Manas Maheshwari**, **Christopher Griffin** and **Alex Rau** improved the
  Ethernet transmit path.

**Wi-Fi fixes from open pull requests**

- **Christopher Griffin** wrote the ath12k transmit power and counter fixes,
  and **Satoshi Ikeuchi** proposed the first one for OpenWrt.
- **Yanghan Ye** and **Tobias Bläser** fixed the power list in iwinfo.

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
- Patches 0551, 0554 to 0559 and 911 to 914, the rebasing and the module
  changes were written with **Claude**, an AI model by Anthropic.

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
