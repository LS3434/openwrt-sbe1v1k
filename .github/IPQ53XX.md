# IPQ53xx routers: work in progress

The `ipq53xx` branch is for bringing hardware offload to IPQ53xx routers,
starting with the Cudy WR11000, the Xiaomi BE6500 and the Mercusys MR47BE v2. It is
based on `wifi-offload`, merged with OpenWrt main of 26 December 2026 (kernel
6.18.68). The SBE1V1K is still in it.

> [!WARNING]
> **Only the Mercusys MR47BE v2 has been tested with this branch so far**, by one
> person for two days. For the other routers, all patches apply and the drivers
> and device trees compile. Make a full backup of the flash first, above all of
> `0:ART`. Do not flash a WR11000 without a serial console.
>
> For the SBE1V1K, use the tested `wifi-offload` branch.

## Routers

| Router | State |
|---|---|
| Cudy WR11000 | New on this branch, ported from r33bnet's tree, not tested here |
| Xiaomi BE6500 (RN02) | New on this branch, ported from Jun-Hyuk Kim's tree, not tested here |
| Mercusys MR47BE v2 | Works: all ports, hardware NAT, PPPoE on a VLAN (with the separate WAN link), all three Wi-Fi bands, Direct Switch on 5 and 6 GHz |
| GL.iNet GL-BE6500, GL-BE9300 | From JiaY-shi's branch, not tested here |
| Ubiquiti U7 Pro XGS | From JiaY-shi's branch, not tested here |

For IPQ54xx there are only the PPE driver patches from JiaY-shi's branch, and
no router.

The Xiaomi BE6500 and the GL.iNet GL-BE6500 are different routers. Take care to
pick the right one in `make menuconfig`.

## Cudy WR11000

The port is by [r33bnet](https://github.com/r33bnet/openwrt/tree/cudy-wr11000),
who runs it on a real router. His
[README](https://github.com/r33bnet/openwrt/blob/cudy-wr11000/docs/cudy-wr11000/README.md)
describes the hardware, the backup, the installation over serial and TFTP and
the way back to the stock firmware.

What differs here:

- **Base:** JiaY-shi's IPQ53xx, PPE and ath12k patches are used instead of the
  ones in r33bnet's tree.
- **Board data:** this ath12k picks it by `qcom,calibration-variant`, so the two
  board files got additional names. The data is unchanged.
- **Switch driver:** the QCA8386 driver is now Jun-Hyuk Kim's version from his
  Xiaomi BE6500 tree. It marks frames with ordinary VLAN tags, which the PPE can
  read. r33bnet's fix for the clock of the CPU port is kept.
- **0606** no longer lets the kernel switch the clock output off on boards that
  do not use it.
- **0607** goes back to an older SPI-NAND page sequence. It also changes the
  driver for the GL-BE6500, which has the same kind of flash.

## Xiaomi BE6500

The port is by [Jun-Hyuk Kim](https://github.com/junkim0215/openwrt/tree/be6500-hwoffload),
who runs it on a real router. IPQ5312, 512 MB RAM, 128 MB flash, four 2.5G ports,
2.4 GHz and 5 GHz. No 6 GHz and no USB.

[His page](https://github.com/junkim0215/xiaomi-be6500-openwrt) describes how to
get root SSH on the stock firmware, the installation without a serial console and
the way back. OpenWrt goes to the second slot (`rootfs_1`) with the
`squashfs-factory.ubi` file. The stock firmware in the first slot is not touched,
and U-Boot goes back to it if OpenWrt does not start.

What differs here:

- **2.4 GHz firmware:** it is in the image, there is nothing to download. It is
  version 1.6-01270. He tested 1.4-01734, so watch this radio first.
- **Wi-Fi:** the two radios are set up as on the GL-BE6500, which has the same
  chips, with the memory layout of the WR11000. JiaY-shi's ath12k recovers from
  firmware crashes itself, so his recovery script is left out.
- **Board data:** his files with additional names. The data is unchanged.
- **0615:** some units have a flash chip that asks for 1-bit ECC. The controller
  can only do 4 or 8 bits, so it uses 4 for them.
- **Left out:** his offload boot guard and status tool, which need his PPE flow
  engine, and his default for packet steering. He measured more speed without
  offload with `packet_steering` set to `2`.

Keep 2.4 GHz at 20 MHz. He reports that 40 MHz can crash the radio firmware.

## Mercusys MR47BE v2

IPQ5322, 1 GB RAM, 128 MB flash, four 2.5G ports, 2.4, 5 and 6 GHz. Only for
**v2** (`Ver: 2.x` on the label). The v1 is an IPQ95xx router with other hardware.

Pick **(separate WAN link)** in `make menuconfig` if your provider uses PPPoE or a
VLAN. The normal image cannot offload a VLAN on the WAN, see
[below](#separate-wan-link).

The hardware details are from two community ports, which run on real routers:
[circassion](https://github.com/circassion/openwrt-mr47be-v2) and
[LycorisWave](https://github.com/LycorisWave/openwrt-mr47be-v2). The switch and
the PPE are set up as on the two routers above, because those ports have no
hardware offload.

**Wi-Fi needs files that are not in this tree.** Without them neither radio starts:

- the 1.1 firmware of both radios (`WLAN.WBE.1.1-03321`). The chip refuses to
  start version 1.6 from the `ath12k-firmware-ipq5332` package on the 2.4 GHz
  radio: `can't start rproc q6wcss: -22`.
- the board data, `bdwlan.b12` (2.4 GHz, as `board.bin`) and `bdwlan.b1015` (5
  and 6 GHz), and `fw_ini_cfg.bin` for 6 GHz.

**The board data for 5 and 6 GHz has to be in a `board-2.bin`** that replaces the
normal one, under the name
`bus=pci,qmi-chip-id=0,qmi-board-id=255,variant=Mercusys-MR47BE-v2`. A `board.bin`
is not enough: the chip reports 255 as its board ID, and the driver then takes the
generic data for that number from the normal `board-2.bin`.

They have no clear licence, so they are not published here. Put them in
`files/lib/firmware/ath12k/` of the build folder, together with this
`files/etc/modules.conf`:

```
options ath12k mlo_topology_v2=0 rx_decap_offload=1
options ath12k_wifi7 ppe_ds_band=0
```

- `mlo_topology_v2=0` describes the two chips to the firmware in the older format
  (ath12k 934).
- `rx_decap_offload=1` lets the firmware turn received frames into Ethernet frames
  (ath12k 936). Firmware 1.1 can do that, but does not advertise it. Without it,
  Direct Switch leaves all uploads to the CPU.
- `ppe_ds_band=0` keeps Direct Switch off after a start. With `5,6` it is on for 5
  and 6 GHz. To turn it on without a restart:

```sh
echo 5,6 > /sys/module/ath12k_wifi7/parameters/ppe_ds_band; wifi down; sleep 3; wifi up
```

The driver changes for firmware 1.1 (ath12k 930 to 933 and 935) and the message
with the reason for a failed start (2003) are from LycorisWave. Set the country
before turning the radios on, the firmware keeps 5 and 6 GHz off without it.

Measured on 29 and 30 December 2026 on a line with about 1 Gbit/s down and 300
Mbit/s up. The PC has a 1 Gbit/s port, the phone is a Wi-Fi 6E one:

| Test | Down | Up | CPU idle |
|---|---|---|---|
| Wired, DHCP, normal image | 927 Mbit/s | 304 Mbit/s | 97 % |
| Wired, DHCP, separate WAN link | 931 Mbit/s | 304 Mbit/s | 97 to 100 % |
| **Wired, PPPoE on VLAN 35, separate WAN link** | 940 Mbit/s | 304 Mbit/s | 97 to 100 % |
| 5 GHz, 160 MHz, DHCP, without Direct Switch | 925 Mbit/s | | 60 % |
| 6 GHz, 160 MHz, DHCP, without Direct Switch | 922 Mbit/s | | 61 % |
| 6 GHz, 80 MHz, DHCP, Direct Switch | 890 Mbit/s | 280 Mbit/s | |
| **5 GHz, PPPoE on VLAN 35, Direct Switch** | 1.2 Gbit/s | 250 Mbit/s | 92 to 97 % |
| 2.4 GHz, 20 MHz | 100 Mbit/s | 130 Mbit/s | |

The front LED is green with an internet connection and orange without, as in the
stock firmware. To find out, the router pings 1.1.1.1, and 8.8.8.8 or an IPv6
address if there is no answer, every 15 seconds. To use other addresses, or to turn
it off (the LED is then green when the router has started):

```sh
uci set system.internet_led=internet_led
uci add_list system.internet_led.host='9.9.9.9'    # other addresses
uci set system.internet_led.enabled='0'            # or turn it off
uci commit system; service internet-led restart
```

Known limits:

- **2.4 GHz:** no Direct Switch. This radio is part of the SoC. Qualcomm's own
  driver, as found in the stock firmware of the Xiaomi BE6500, also has Direct
  Switch for the PCIe radio only, and its device tree has no interrupts for it on
  the 2.4 GHz radio. Hardware NAT works, and the CPU stays above 90 % idle.
- **2.4 GHz downloads** are slower than the link allows, with some lost packets.

Installation:

1. Install LycorisWave's build with his installer. It goes to the slot that is not
   in use, and the stock firmware stays in the other one.
2. Back up all partitions over SSH, above all `0:art` and `tp_data`. They hold the
   calibration and the MAC addresses of this one router.
3. Install the `squashfs-sysupgrade.bin` from this branch, without keeping the
   settings. It replaces the slot that is running.

To go back to the stock firmware, set the other slot with
`fw_setenv tp_boot_idx 0` (or `1`) and reboot.

The two ports disagree on the order of the LAN sockets. This one follows
circassion: LAN1 is switch port 4, LAN2 port 3, LAN3 port 2, which is right. The
LEDs of LAN1 and LAN3 are the other way around than in both ports.

## Hardware offload on routers with the QCA8386

The code for wired NAT and PPPoE is in, and tested on the Mercusys MR47BE v2 only.
On all three routers LAN and WAN are ports of the same switch, and share one 2.5
Gbit/s link to the SoC in the normal image. That needed:

- **VLAN tags from the switch** (`tag_8021q`), set in the device trees.
- **0613:** LAN and WAN each get their own interface and MAC address in the PPE.
  Before, both used the one of the shared port.
- **0614:** PPPoE on a switch port. The PPE treats it like PPPoE on a VLAN, with
  the tag of the switch as the VLAN.
- **2001-02:** fixes a kernel crash in the VLAN tagger with flow offload.
- **0610 to 0612:** a more reliable start of the switch and of its link to the
  SoC. 0612 only acts on IPQ53xx.

Jun-Hyuk Kim measured about 2 Gbit/s at 1 % CPU on the Xiaomi BE6500. He
uses a different PPE flow engine, so his result does not apply to this branch.

| Traffic | Normal image | Separate WAN link |
|---|---|---|
| WAN with DHCP or a static address, IPv4 | Hardware offload | Hardware offload |
| The same with IPv6 | Expected, not tested | Expected, not tested |
| WAN with PPPoE, no VLAN | Expected, not tested | Expected, not tested |
| WAN on a VLAN (`wan.35`) with PPPoE | CPU: the frames have two tags, the switch's and the VLAN's | Hardware offload |
| Bridge with VLAN filtering | Not supported by the switch driver | Not supported by the switch driver |

The GL.iNet GL-BE6500 and GL-BE9300 have a WAN port of their own on the SoC, as
the SBE1V1K does. PPPoE on a VLAN takes the same path there as on the SBE1V1K.

### Separate WAN link

All three routers with this switch have a second 2.5 Gbit/s link from the switch
to the SoC, and their stock firmware uses it. To use it here, pick **Cudy WR11000**,
**Xiaomi BE6500** or **Mercusys MR47BE v2** with **(separate WAN link,
experimental)** in `make menuconfig`. **It works on the Mercusys MR47BE v2**, with
the WAN at 1 and 2.5 Gbit/s. It has not run on the other two.

The switch then passes the WAN jack through to PPE port 2 without a tag of its
own, and `wan` is a port of the PPE, as on the SBE1V1K:

- PPPoE and VLANs on the WAN, also both together, take the same offload path as
  on the SBE1V1K.
- WAN and LAN have 2.5 Gbit/s each.
- The WAN jack stays the same, and `ethtool wan` shows its real speed.

How it is done: the switch driver connects switch ports 1 and 5 to each other
only (`qca,wan-ethernet`, `qca,wan-port`), 0616 starts the second link in the
switch and keeps it at 2.5 Gbit/s for every speed of the jack, and 0617 makes the
PPE driver wait for the PHY.

Test it after the normal image works. Both images can be installed over each
other with `sysupgrade`. If the WAN stays down, LAN and Wi-Fi should still work.
Useful output:

```sh
cat /sys/kernel/debug/qca8386/ports    # wan_link, and ports 1 and 5
ethtool wan
dmesg | grep -iE 'qca8386|qca8084|PCS0|port 5'
```

On the Xiaomi BE6500 the second link was found in the stock firmware 1.0.42. Its
device tree sets switch ports 0 and 5 to 2.5 Gbit/s, and it sends two sockets over
each link. It does not give one link to the WAN, as is done here.

Order of the tests on a router that has not run this branch yet:

1. Boot the normal image and check Ethernet, Wi-Fi and installing, with offload off.
2. Try hardware NAT with DHCP. `/sys/kernel/debug/qca8386/ports` shows the state of
   the switch.
3. Try the image with the separate WAN link, first with DHCP, then with PPPoE.
4. Then Direct Switch.

## Changes for all routers

These are also for the SBE1V1K, and will move to `wifi-offload` once they are
tested there. 0619, 927 and 611 are from
[VIKINGYFY's tree](https://github.com/VIKINGYFY/immortalwrt), adapted to this one.

- **0619:** the PPE hands the packets that open and close a TCP connection to the
  CPU. Before, it forwarded them itself, and closed connections stayed in the
  offload table until they had been idle for long enough.
- **ath12k 927 and mac80211 611:** traffic that a Wi-Fi client sends over Direct
  Switch is counted for the client, with the right receive rate. Before, `iw`
  could show 6 Mbit/s. Clients that use several links at once (MLO) are not
  included, they do not use Direct Switch.
- **ath12k 928 and 0620:** the interrupts of the Wi-Fi radios and of Direct Switch
  are spread over the CPU cores, with a different core for each radio. Before, all
  of them ran on core 0. The same placement, set by hand, ran on the SBE1V1K
  during a speed test on 5 GHz. The patches themselves have not run on a router.
  On IPQ53xx, JiaY-shi's `40-smp-affinity` script runs later and keeps the PCIe
  radio on cores 2 and 3, as he set it up, so there only 0620 has an effect.

- **mac80211 612:** a 5 GHz network on a DFS channel (160 MHz on channel 36
  includes some) went down one minute after another network was turned on. ath12k
  sets the same country rules again for every new network, and the kernel then
  forgot that the channel had been checked for radar. Before that, hostapd logged
  `Failed to set beacon parameters` every 6 seconds. Seen on the Mercusys MR47BE
  v2, the fix has not been tested yet.

To test, run an upload from a phone on 5 or 6 GHz and look at `rx bytes` and
`rx bitrate`, then open and close many web pages:

```sh
iw dev                                             # names of the interfaces
iw dev phy0.1-ap0 station dump | grep -E 'Station|rx (bytes|bitrate)'
grep -c HW_OFFLOAD /proc/net/nf_conntrack          # should fall again soon
grep -E 'DP_EXT_IRQ|qcom-ppe-ds' /proc/interrupts  # not only in the CPU0 column
```

## New from JiaY-shi (28 December 2026)

The new commits of his `flint3e-support` branch are included:

- **0546 and 0547:** Direct Switch traffic from Wi-Fi clients that ends up at the
  CPU is counted on the network interface. The totals for each virtual port are
  in `direct_switch`, see below. Written for IPQ53xx, not checked on the SBE1V1K.
- **0550 to 0559 (`crypto-safexcel`) and 2000-22:** the crypto engine of the
  IPQ53xx. It can speed up IPsec, but not WireGuard. The module is not selected by
  default here: `make menuconfig` → Kernel modules → Cryptographic API modules →
  `kmod-crypto-hw-safexcel`.
- **ath12k 908-01 to 908-04 and hostapd:** an access point with several links can
  tell its clients to leave a link for a while. Only on IPQ53xx, and only when both
  radios run firmware 1.6, so not on the Mercusys MR47BE v2.
- **ath12k 907-10 and 907-11:** fixes for a router that is itself a Wi-Fi client
  on several links.

```sh
cat /sys/kernel/debug/ppe/direct_switch            # Direct Switch and its counters
lsmod | grep safexcel                              # is the crypto engine loaded
grep -B1 -A3 safexcel /proc/crypto                 # what it offers
```

## Offload usage in LuCI

The package `luci-app-ppe-status` adds a section to the LuCI overview page. It
shows how full the flow table of the PPE is, and how many of the flows are IPv4
and IPv6. One connection takes two flows, one for each direction. It is not
selected by default: `make menuconfig` → LuCI → Applications. The idea is from
[VIKINGYFY's tree](https://github.com/VIKINGYFY/immortalwrt), the code is not.

## Build

```sh
./scripts/feeds update -a && ./scripts/feeds install -a
make menuconfig   # Qualcomm Atheros 802.11be → IPQ53xx → your router
make -j$(nproc)
```

## Credits

- **[r33bnet](https://github.com/r33bnet)** wrote the WR11000 port: device tree,
  installation, clock, flash and memory fixes (0609, 0618), and the ath12k fixes
  921 to 926.
- **[louij2](https://github.com/louij2/linksys-spnmx57-openwrt)** published the
  QCA8386 switch driver and PHY patches, made for the Linksys SPNMX57
  (OpenWrt PR #25902).
- **[Jun-Hyuk Kim](https://github.com/junkim0215/openwrt/tree/be6500-hwoffload)**
  added the VLAN tags to the QCA8386 driver, found the settings of the switch by
  measuring on a Xiaomi BE6500, and wrote 0610 to 0612 and 2001-02. The Xiaomi
  BE6500 port is his too.
- **[circassion](https://github.com/circassion/openwrt-mr47be-v2)** and
  **[LycorisWave](https://github.com/LycorisWave/openwrt-mr47be-v2)** worked out the
  hardware of the Mercusys MR47BE v2. The loader fix (2002) and the changes for
  Wi-Fi firmware 1.1 (930 to 933, 935, 2003) are from LycorisWave.
- **[VIKINGYFY](https://github.com/VIKINGYFY/immortalwrt)** wrote the TCP fix (0619)
  and the Direct Switch receive counters (927 and 611).
- **Christopher Griffin** wrote the patch that spreads the Wi-Fi interrupts (928).
- **George Moussalem** wrote the ECC default (0615).
- **Kamil Bienkiewicz** wrote the checksum fallback (0600).
- **[JiaY-shi](https://github.com/JiaY-shi)** wrote the IPQ53xx support this
  builds on, and the crypto engine support.

The port to this tree was made with **Claude**, an AI model by Anthropic. The
[main README](README.md#credits) lists everyone else.
