# OpenWrt with hardware offload for IPQ53xx routers

NAT, PPPoE, VLAN and Wi-Fi traffic is handled by the packet engine (PPE) of the
Qualcomm IPQ53xx instead of the CPU. That includes Direct Switch, where packets
move between the PPE and the Wi-Fi chip without the CPU touching them. On the
Mercusys MR47BE v2, a phone gets 1.2 Gbit/s over a PPPoE line on a VLAN while the
CPU stays more than 90% idle.

Most of this is other people's work. This branch collects it, adds what was
missing and records what has been tested. See [Credits](#credits).

> [!WARNING]
> This is a personal test tree. It is not an official OpenWrt release and comes
> with no support or warranty. **Only the Mercusys MR47BE v2 has been tested
> here.** Back up the whole flash before you install anything, above all the `0:ART`
> partition with the calibration of your router.

For the Spectrum SBE1V1K (IPQ9570), see the [main README](README.md).

## Contents

- [Routers](#routers)
- [Test results](#test-results)
- [Turn on hardware offload](#turn-on-hardware-offload)
- [Direct Switch](#direct-switch)
- [Mercusys MR47BE v2](#mercusys-mr47be-v2)
- [Cudy WR11000](#cudy-wr11000)
- [Xiaomi BE6500](#xiaomi-be6500)
- [GL.iNet and Ubiquiti](#glinet-and-ubiquiti)
- [IPQ54xx](#ipq54xx)
- [Separate WAN link](#separate-wan-link)
- [Build](#build)
- [What was added](#what-was-added)
- [Findings](#findings)
- [Credits](#credits)
- [License](#license)

## Routers

| Router | SoC | Wi-Fi | State |
|---|---|---|---|
| **Mercusys MR47BE v2** | IPQ5322 | 2.4, 5, 6 GHz | **Tested, works.** [Needs Wi-Fi files](#wi-fi-files) that are not in this tree |
| Cudy WR11000 | IPQ5322 | 2.4, 5, 6 GHz | Compiles, not tested here |
| Xiaomi BE6500 (RN02) | IPQ5312 | 2.4, 5 GHz | Compiles, not tested here |
| GL.iNet GL-BE6500 | IPQ53xx | 2.4, 5 GHz | From JiaY-shi's branch, not tested here |
| GL.iNet GL-BE9300 | IPQ53xx | 2.4, 5, 6 GHz | From JiaY-shi's branch, not tested here |
| Ubiquiti UniFi U7 Pro XGS | IPQ53xx | 2.4, 5, 6 GHz | From JiaY-shi's branch, not tested here |

The Xiaomi BE6500 and the GL.iNet GL-BE6500 are different routers. Take care to
pick the right one in `make menuconfig`.

**What works, on the Mercusys MR47BE v2:**

| Feature | State |
|---|---|
| Hardware NAT, IPv4 | Works |
| PPPoE on a VLAN, in hardware | Works, with the WAN at 2.5 Gbit/s |
| Wi-Fi on all three bands | Works, 160 MHz on 5 and 6 GHz |
| Direct Switch on 5 and 6 GHz, both directions | Works |
| 5 GHz at 160 MHz, which includes radar channels, together with 6 GHz | Works |
| Direct Switch on 2.4 GHz | [Not possible so far](#findings) |
| IPv6 offload, PPPoE without a VLAN | Not tested |
| Multi-link (MLO) networks | Not tested |

## Test results

Mercusys MR47BE v2, kernel 6.18.68, 29 and 30 December 2026. The line has about
1 Gbit/s down and 300 Mbit/s up. The PC has a 1 Gbit/s port, the phone supports
Wi-Fi 6E. The tests with Direct Switch used fast.com, which can show short peaks.

| Test | Wi-Fi firmware | Down | Up | CPU idle |
|---|---|---|---|---|
| **Wired, PPPoE on VLAN 35** | | 940 Mbit/s | 304 Mbit/s | 97 to 100% |
| **5 GHz, PPPoE on VLAN 35, Direct Switch** | 1.1 | 1.2 Gbit/s | 250 Mbit/s | 92 to 97% |
| Wired, DHCP | | 931 Mbit/s | 304 Mbit/s | 97 to 100% |
| 5 GHz, 160 MHz, DHCP, Direct Switch | 1.4 | 980 Mbit/s | 290 Mbit/s | |
| 6 GHz, 80 MHz, DHCP, Direct Switch | 1.4 | 930 Mbit/s | 290 Mbit/s | |
| 5 GHz, 160 MHz, DHCP, without Direct Switch | 1.1 | 925 Mbit/s | | 60% |
| 6 GHz, 160 MHz, DHCP, without Direct Switch | 1.1 | 922 Mbit/s | | 61% |
| **2.4 GHz, 20 MHz** | 1.4 | 180 Mbit/s | 150 Mbit/s | |
| 2.4 GHz, 20 MHz | 1.1 | 100 Mbit/s | 130 Mbit/s | |

These are single measurements by one person. Long heavy load and many clients
have not been tested.

## Turn on hardware offload

Both options are needed. With only `flow_offloading_hw` set, all traffic still
goes through the CPU.

```sh
uci set firewall.@defaults[0].flow_offloading='1'
uci set firewall.@defaults[0].flow_offloading_hw='1'
uci commit firewall
service firewall restart
```

To check it, start a download and run:

```sh
head /sys/kernel/debug/ppe/flows
```

`bound:1` means that the offload is on. `unsupported` and `failed` should stay at
0. The table has room for 2048 flows, and one connection takes two of them.

`luci-app-ppe-status` shows the use of the table on the LuCI overview page. It is
not selected by default: `make menuconfig` → LuCI → Applications.

The LAN and WAN ports count all traffic, also what the hardware forwards, and so do
the Wi-Fi networks with Direct Switch. `br-lan` and `pppoe-wan` count only what the
CPU sees.

## Direct Switch

With ordinary offload, the CPU still passes every packet to and from Wi-Fi once.
With Direct Switch, the PPE and the Wi-Fi chip share their rings.

It is on by default for the Wi-Fi chip on PCIe, which has the 5 GHz and, on
tri-band routers, the 6 GHz radio. It needs hardware offload to be on. To change
the bands for clients that connect afterwards:

```sh
echo 0 > /sys/module/ath12k_wifi7/parameters/ppe_ds_band      # off
echo 5,6 > /sys/module/ath12k_wifi7/parameters/ppe_ds_band    # 5 and 6 GHz
wifi down; sleep 3; wifi up
```

To keep it off after a restart, add `options ath12k_wifi7 ppe_ds_band=0` to
`/etc/modules.conf`.

To see whether it is used:

```sh
dmesg | grep -i "direct switch active"     # one line per client that connects
cat /sys/kernel/debug/ppe/direct_switch
```

`down_desc` counts packets to Wi-Fi clients and `up_desc` packets from them.
`faulted` should be 0. `refill_fail` may grow: packets had to wait for a slower
client, they were not lost.

Clients that use several links at once (MLO) get hardware NAT, but no Direct
Switch.

## Mercusys MR47BE v2

IPQ5322, 1 GB RAM, 128 MB flash, four 2.5G ports. Only for **v2** (`Ver: 2.x` on the
label). The v1 is an IPQ95xx router with other hardware.

### Wi-Fi files

**Without these files no radio starts.** They come from the vendor firmware and have
no clear licence, so they are not published here:

| File in `files/lib/firmware/ath12k/` | What it is |
|---|---|
| `IPQ5332/hw1.0/` | Firmware of the 2.4 GHz radio (`q6_fw0.*`, `q6_fw1.*`), and the board data of this router (`bdwlan.b12`) as `board.bin` |
| `QCN9274/hw2.0/` | Firmware of the 5 and 6 GHz chip (`amss_dualmac.bin` and `m3.bin`, packed into `firmware-2.bin`), `fw_ini_cfg.bin`, and a `board-2.bin` made from `bdwlan.b1015` |

Use the same version for both chips:

| Version | Where it comes from | Result |
|---|---|---|
| **1.4** (`WLAN.WBE.1.4-01734`) | TP-Link Archer BE550 **v2**, firmware 1.3.3 | **Best.** 2.4 GHz downloads are almost twice as fast |
| 1.1 (`WLAN.WBE.1.1-03321`) | Stock firmware 1.1.11 of the MR47BE v2 | Works, 2.4 GHz is slow |
| 1.6 | OpenWrt | Refused on 2.4 GHz: `can't start rproc q6wcss: -22` |

- **Take the board data from the MR47BE v2,** also with firmware 1.4. It belongs to
  the hardware of the router, not to the firmware. The same goes for `regdb.bin`.
- **Never install the Archer BE550 firmware itself.** Only these files are needed. The
  download is encrypted, and
  [tplink_decrypt](https://github.com/sidhantgoel/tplink_decrypt) opens it.
- **`board-2.bin` must contain only the data of this router,** under the name
  `bus=pci,qmi-chip-id=0,qmi-board-id=255,variant=Mercusys-MR47BE-v2`. The chip
  reports 255 as its board ID. With the normal `board-2.bin`, the driver takes the
  generic data for that number.
- **Keep 2.4 GHz at 20 MHz.** Jun-Hyuk Kim reports that 40 MHz can crash the radio
  firmware on the Xiaomi BE6500, with the same version 1.4.

Both versions were tested with this in `files/etc/modules.conf`:

```
options ath12k mlo_topology_v2=0 rx_decap_offload=1
```

- `mlo_topology_v2=0` describes the two chips to the firmware in the older format.
- `rx_decap_offload=1` lets the firmware turn received frames into Ethernet frames.
  With firmware 1.1, Direct Switch leaves all uploads to the CPU without it.

`sysupgrade` keeps this file with the settings, so a later change in the build
folder has to be made on the router as well.

### Install

1. Install [LycorisWave's build](https://github.com/LycorisWave/openwrt-mr47be-v2)
   with his installer. It goes to the slot that is not in use, and the stock
   firmware stays in the other one.
2. Back up all partitions over SSH, above all `0:art` and `tp_data`. They hold the
   calibration and the MAC addresses of this one router. Copy the backup to a PC.
3. Flash the `squashfs-sysupgrade.bin` from this branch without keeping the settings
   (`sysupgrade -n`). It replaces the slot that is running.
4. Set the country before turning the radios on. The firmware keeps 5 and 6 GHz off
   without it.

**Back to the stock firmware:** `fw_setenv tp_boot_idx 0` and reboot, if it is in the
first slot. If the router does not start, hold Reset while turning it on, for 10 to
25 seconds, and upload the official firmware on the recovery page.

### Front LED

It is green with an internet connection and orange without, as in the stock
firmware. It has a red and a green LED inside, and orange is both together. While the
router starts or installs an image, red blinks. To find out, the router pings 1.1.1.1 every 15 seconds, and 8.8.8.8 or an
IPv6 address if there is no answer. To use other addresses or turn it off:

```sh
uci set system.internet_led=internet_led
uci add_list system.internet_led.host='9.9.9.9'    # other addresses
uci set system.internet_led.enabled='0'            # or turn it off
uci commit system; service internet-led restart
```

## Cudy WR11000

> [!CAUTION]
> Do not flash it without a serial console. This branch has never run on it.

The port is by [r33bnet](https://github.com/r33bnet/openwrt/tree/cudy-wr11000), who
runs it on a real router. His
[README](https://github.com/r33bnet/openwrt/blob/cudy-wr11000/docs/cudy-wr11000/README.md)
describes the hardware, the backup, the installation over serial and TFTP and the
way back to the stock firmware.

What differs here:

- JiaY-shi's IPQ53xx, PPE and ath12k patches are used instead of the ones in
  r33bnet's tree.
- The QCA8386 switch driver is Jun-Hyuk Kim's version, which marks frames with
  ordinary VLAN tags that the PPE can read. r33bnet's clock fix is kept.
- 0607 goes back to an older SPI-NAND page sequence. It also changes the driver for
  the GL-BE6500, which has the same kind of flash.

## Xiaomi BE6500

IPQ5312, 512 MB RAM, 128 MB flash, four 2.5G ports. No 6 GHz and no USB.

The port is by [Jun-Hyuk Kim](https://github.com/junkim0215/openwrt/tree/be6500-hwoffload),
who runs it on a real router. [His page](https://github.com/junkim0215/xiaomi-be6500-openwrt)
describes how to get root SSH on the stock firmware, the installation without a
serial console and the way back. OpenWrt goes to the second slot (`rootfs_1`) with
the `squashfs-factory.ubi` file. The stock firmware in the first slot is not
touched, and U-Boot goes back to it if OpenWrt does not start.

What differs here:

- **2.4 GHz firmware:** version 1.6-01270 is in the image, there is nothing to
  download. He tested 1.4-01734, so watch this radio first.
- **Offload:** JiaY-shi's PPE flow engine instead of his. His boot guard and status
  tool belong to that engine and are left out.
- **Recovery:** ath12k recovers from firmware crashes itself, so his script for that
  is left out.
- **0615:** some units have a flash chip that asks for 1-bit ECC. The controller can
  only do 4 or 8 bits, so it uses 4 for them.

Keep 2.4 GHz at 20 MHz. He reports that 40 MHz can crash the radio firmware.

## GL.iNet and Ubiquiti

The GL-BE6500, the GL-BE9300 and the UniFi U7 Pro XGS come unchanged from
[JiaY-shi's branch](https://github.com/JiaY-shi/openwrt/tree/flint3e-support). Please
look there for installation. The two GL.iNet routers have a WAN port of their own on
the SoC, so PPPoE on a VLAN takes the same path as on the SBE1V1K.

## IPQ54xx

**There are no images for IPQ54xx routers yet.** The PPE driver in this branch knows
the IPQ5424, but there is no `ipq54xx` target and no router.

[OpenWrt PR #27342](https://github.com/openwrt/openwrt/pull/27342) by Alan Gao adds
both: the IPQ5424 platform with Ethernet and Wi-Fi, and the Wallys DR5424S. Once that
is in OpenWrt, the offload can be tried on top of it. Nobody has tested that with
this branch.

## Separate WAN link

The Mercusys MR47BE v2, the Cudy WR11000 and the Xiaomi BE6500 have the same switch, a
QCA8386, with all four sockets. It has two 2.5 Gbit/s links to the SoC. There are two
ways to use them:

| | One shared link | Separate WAN link |
|---|---|---|
| Used by | Cudy WR11000, Xiaomi BE6500 | Mercusys MR47BE v2 |
| `wan` is | a port of the switch | a port of the PPE |
| WAN with DHCP | Hardware offload | Hardware offload |
| PPPoE without a VLAN | Hardware offload, not tested | Hardware offload, not tested |
| VLAN on the WAN, with or without PPPoE | CPU, as the frames have two tags | Hardware offload |
| Bandwidth | 2.5 Gbit/s for LAN and WAN together | 2.5 Gbit/s each |

It works on the Mercusys MR47BE v2 with the WAN at 1 and 2.5 Gbit/s. For the other two
there is a second image, **(separate WAN link, experimental)** in `make menuconfig`,
which has not been tested. Both images can be installed over each other with
`sysupgrade`. Try the normal one first.

How it is done: the switch driver connects switch ports 1 and 5 to each other only
(`qca,wan-ethernet`, `qca,wan-port`), 0616 starts the second link and keeps it at 2.5
Gbit/s for every speed of the socket, and 0617 makes the PPE driver wait for the PHY.

If the WAN does not work, this output helps:

```sh
cat /sys/kernel/debug/qca8386/ports    # wan_link, and ports 1 and 5
ethtool wan
dmesg | grep -iE 'qca8386|qca8084|PCS0|port 5'
```

Bridges with VLAN filtering are not supported by the switch driver.

## Build

Install the
[OpenWrt build requirements](https://openwrt.org/docs/guide-developer/toolchain/install-buildsystem)
first.

```sh
git clone -b ipq53xx https://github.com/LS3434/openwrt-sbe1v1k.git openwrt-ipq53xx
cd openwrt-ipq53xx

./scripts/feeds update -a
./scripts/feeds install -a

make menuconfig   # Qualcomm Atheros 802.11be → IPQ53xx → your router
make -j$(nproc)
```

The images end up in `bin/targets/qualcommbe/ipq53xx/`. For the Mercusys MR47BE v2,
add the [Wi-Fi files](#wi-fi-files) before the last step.

## What was added

The base is the `wifi-offload` branch of this repository, with OpenWrt main of 26
December 2026 and [JiaY-shi's](https://github.com/JiaY-shi/openwrt/tree/flint3e-support)
changes up to 28 December 2026.

### Ethernet and offload

In [`target/linux/qualcommbe/patches-6.18`](../target/linux/qualcommbe/patches-6.18):

| Patch | What it does | Author |
|---|---|---|
| 0600 | Lets the CPU do the checksum of frames the PPE cannot read | Kamil Bienkiewicz |
| 0601 to 0603 | QCA8386 switch driver and the start of its PHYs | louij2, driver extended by Jun-Hyuk Kim, port counters by this project |
| 0604 to 0607, 0609, 0618 | Clock, flash and memory fixes | r33bnet |
| 0610 to 0612 | More reliable start of the switch and of its link to the SoC | Jun-Hyuk Kim |
| 0613 | Gives LAN and WAN their own interface and MAC address in the PPE when they share a link | This project |
| 0614 | Offloads PPPoE on a port of the switch | This project |
| 0615 | Uses 4-bit ECC for flash chips that ask for less | George Moussalem |
| 0616, 0617 | The separate WAN link | This project |
| 0619 | Hands the packets that open and close a TCP connection to the CPU, so that closed connections leave the offload table | VIKINGYFY |
| 0620 | Spreads the Direct Switch interrupts over the CPU cores | This project |
| 0621, mac80211 613 | Count Direct Switch traffic for the Wi-Fi networks (`phy0.1-ap0`), so that LuCI shows it | This project |
| 2000-22, crypto 0550 to 0559 | The crypto engine, for IPsec. The module `kmod-crypto-hw-safexcel` is not selected by default | JiaY-shi |
| 2001-02 | Fixes a kernel crash in the VLAN tagger with flow offload | Jun-Hyuk Kim |
| 2002, 2003 | Loads the older 2.4 GHz firmware of the MR47BE v2, and reports why a processor does not start | LycorisWave |

### Wi-Fi

In [`package/kernel/mac80211/patches`](../package/kernel/mac80211/patches):

| Patch | What it does | Author |
|---|---|---|
| ath12k 908-01 to 908-04 | An access point with several links can tell its clients to leave one for a while. Needs firmware 1.6 on both chips | JiaY-shi |
| ath12k 921, 923 to 926 | Country, memory and statistics fixes | r33bnet |
| ath12k 927, mac80211 611 | Counts what clients send over Direct Switch | VIKINGYFY |
| ath12k 928 | Spreads the Wi-Fi interrupts over the CPU cores | Christopher Griffin |
| ath12k 930 to 933 | Support for firmware 1.1 | LycorisWave |
| ath12k 934 | The parameter `mlo_topology_v2` | This project |
| ath12k 935 | Uses three transmit rings on the 2.4 GHz radio | LycorisWave |
| ath12k 936 | The parameter `rx_decap_offload` | This project, after an idea of LycorisWave |
| ath12k 937 | Gives the temperature sensor of each radio its own name, so that statistics can tell them apart | This project |
| mac80211 612 | Keeps a 5 GHz network on a radar channel running when another network is turned on | This project |
| [iwinfo 103, 104](../package/network/utils/iwinfo/patches) | Shows the right chip name for each radio in LuCI | This project |

Most of these will move to the `wifi-offload` branch for the SBE1V1K once they are
tested there.

## Findings

Notes for anyone working on this chip or on a similar router.

**Wi-Fi firmware**

- **The MR47BE v2 seems to want firmware for 2.4 GHz that TP-Link has signed.** Version
  1.1 and the 1.4 of the Archer BE550 v2 carry a signature of Qualcomm and one of
  TP-Link, with the same key and the same model data. Both start. The 1.6 of OpenWrt
  has only a test signature of Qualcomm and is refused with `-22`. The firmware of the
  5 and 6 GHz chip has no signature of TP-Link.
- **The signature is not always at the same place.** In `q6_fw0.mdt` it is at 0x1000 in
  version 1.1, and right behind the header in 1.4. The loader of Linux moves it there,
  which the router refuses with 1.1, so 2002 passes the file unchanged. This may be
  why older TP-Link firmware does not start on other IPQ5332 routers either.
- **Version 1.1 can do more than it says.** It does not advertise the Ethernet offload, so
  the driver never asked for it. Direct Switch then worked for downloads only. When
  asked, the firmware does it (936).
- **The generic board data hides a missing file.** The chip reports the board ID 255,
  and the normal `board-2.bin` has an entry for it. The radio starts, but with the
  data of another board.

**Radios**

- **Direct Switch on 2.4 GHz would have to be invented.** This radio is part of the
  SoC. Qualcomm's own driver, as found in the stock firmware of the Xiaomi BE6500,
  has Direct Switch for the PCIe chip only, and its device tree has no interrupts for
  it on the 2.4 GHz radio. The CPU was 97% idle at 100 Mbit/s without it.
- **A 5 GHz network on a radar channel went down one minute after another network was
  turned on.** ath12k sets the same country rules again for every new network. The
  kernel then forgot that the channel had been checked for radar. hostapd logged
  `Failed to set beacon parameters` every 6 seconds, and after 60 seconds the kernel
  stopped the network. 160 MHz on channel 36 includes radar channels. 612 leaves the
  channels alone if the rules are the same, and both networks then stay on.
- **The interrupt of the fourth transmit ring hardly ever fires** on the 2.4 GHz
  radio: 267 times, against 4039 to 7193 for the others. LycorisWave found this, and
  three rings avoid it (935).

**Ethernet**

- **A second tag stops the offload.** On a shared link, the switch marks frames with a
  VLAN tag of its own. A VLAN on the WAN then makes two tags. With the separate WAN
  link there is only the one of the provider.
- **Watch the speed of the port.** A download of 94 Mbit/s on any band means that a
  cable has fallen back to 100 Mbit/s: `cat /sys/class/net/wan/speed`.

## Credits

Thank you to everyone whose work made this possible.

- **[JiaY-shi](https://github.com/JiaY-shi)** wrote the IPQ53xx support this builds on,
  Direct Switch and the crypto engine support.
- **Kenneth Kasilag** ([hurrian](https://github.com/hurrian)) wrote the PPE offload
  itself, proposed for OpenWrt in
  [PR #24178](https://github.com/openwrt/openwrt/pull/24178).
- **[r33bnet](https://github.com/r33bnet)** wrote the Cudy WR11000 port and many of the
  fixes for it.
- **[Jun-Hyuk Kim](https://github.com/junkim0215)** wrote the Xiaomi BE6500 port, added
  the VLAN tags to the switch driver and found the settings of the switch by
  measuring.
- **[louij2](https://github.com/louij2/linksys-spnmx57-openwrt)** published the QCA8386
  switch driver and PHY patches, made for the Linksys SPNMX57
  ([PR #25902](https://github.com/openwrt/openwrt/pull/25902)).
- **[LycorisWave](https://github.com/LycorisWave/openwrt-mr47be-v2)** and
  **[circassion](https://github.com/circassion/openwrt-mr47be-v2)** worked out the
  hardware of the Mercusys MR47BE v2. LycorisWave also made the installer and the
  driver changes for Wi-Fi firmware 1.1.
- **[VIKINGYFY](https://github.com/VIKINGYFY/immortalwrt)** wrote the TCP fix and the
  Direct Switch receive counters. The offload counter in LuCI is his idea.
- **Christopher Griffin**, **George Moussalem** and **Kamil Bienkiewicz** wrote the
  patches listed under their names above.
- **Łukasz Szczur** ([LS3434](https://github.com/LS3434)) put the branch together and
  tested it on the Mercusys MR47BE v2. The patches marked "This project" and the
  porting were done with **Claude**, an AI model by Anthropic.

The [main README](README.md#credits) lists everyone else. **If someone is missing
here, please open an issue** and I will correct it.

## License

OpenWrt is licensed under [GPL-2.0](../COPYING). Patches keep the license of the code
they change. The general OpenWrt README is [here](../README.md).
