# IPQ53xx routers: work in progress

The `ipq53xx` branch is for bringing hardware offload to IPQ53xx routers,
starting with the Cudy WR11000. It is based on `wifi-offload`, merged with
OpenWrt main of 26 December 2026 (kernel 6.18.68). The SBE1V1K is still in it.

> [!WARNING]
> **Nothing on this branch has run on a router yet.** All patches apply, and
> the changed drivers and the WR11000 device tree compile. No complete image
> has been built. Do not flash it to a WR11000 without a serial console and a
> full backup of the flash, above all of `0:ART`.
>
> For the SBE1V1K, use the tested `wifi-offload` branch.

## Routers

| Router | State |
|---|---|
| Cudy WR11000 | New on this branch, ported from r33bnet's tree, not tested here |
| GL.iNet GL-BE6500, GL-BE9300 | From JiaY-shi's branch, not tested here |
| Ubiquiti U7 Pro XGS | From JiaY-shi's branch, not tested here |

For IPQ54xx there are only the PPE driver patches from JiaY-shi's branch, and
no router.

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

### Hardware offload

The code for wired NAT and PPPoE is in, but **it has never run**. On the WR11000,
LAN and WAN are ports of the same switch, on one 2.5 Gbit/s port of the SoC. That
needed:

- **VLAN tags from the switch** (`tag_8021q`), set in the device tree.
- **0613:** LAN and WAN each get their own interface and MAC address in the PPE.
  Before, both used the one of the shared port.
- **0614:** PPPoE on a switch port. The PPE treats it like PPPoE on a VLAN, with
  the tag of the switch as the VLAN.
- **2001-02:** fixes a kernel crash in the VLAN tagger with flow offload.
- **0610 to 0612:** a more reliable start of the switch and of its link to the
  SoC. 0612 only acts on IPQ53xx.

Jun-Hyuk Kim measured about 2 Gbit/s at 1 % CPU on the Xiaomi BE6500, which has
the same switch. He uses a different PPE flow engine, so his result does not
prove that this branch works.

| Traffic on the WR11000 | Expected |
|---|---|
| WAN with DHCP or a static address, IPv4 and IPv6 | Hardware offload, to be tested |
| WAN with PPPoE, no VLAN | Hardware offload, to be tested |
| WAN on a VLAN (`wan.35`), with or without PPPoE | CPU: the frames have two tags, the switch's and the VLAN's |
| Bridge with VLAN filtering | Not supported by the switch driver |

The GL.iNet GL-BE6500 and GL-BE9300 have a WAN port of their own on the SoC, as
the SBE1V1K does. PPPoE on a VLAN takes the same path there as on the SBE1V1K.

Next steps:

1. Boot it and check Ethernet, Wi-Fi and installing, with offload off.
2. Try hardware NAT with DHCP, then PPPoE without a VLAN.
   `/sys/kernel/debug/qca8386/ports` shows the state of the switch.
3. Then a VLAN on the WAN port, and Direct Switch.

## Build

```sh
./scripts/feeds update -a && ./scripts/feeds install -a
make menuconfig   # Qualcomm Atheros 802.11be → IPQ53xx → Cudy WR11000
make -j$(nproc)
```

## Credits

- **[r33bnet](https://github.com/r33bnet)** wrote the WR11000 port: device tree,
  installation, clock, flash and memory fixes, and the ath12k fixes 921 to 926.
- **[louij2](https://github.com/louij2/linksys-spnmx57-openwrt)** published the
  QCA8386 switch driver and PHY patches, made for the Linksys SPNMX57
  (OpenWrt PR #25902).
- **[Jun-Hyuk Kim](https://github.com/junkim0215/openwrt/tree/be6500-hwoffload)**
  added the VLAN tags to the QCA8386 driver, found the settings of the switch by
  measuring on a Xiaomi BE6500, and wrote 0610 to 0612 and 2001-02.
- **Kamil Bienkiewicz** wrote the checksum fallback (0600).
- **[JiaY-shi](https://github.com/JiaY-shi)** wrote the IPQ53xx support this
  builds on.

The port to this tree was made with **Claude**, an AI model by Anthropic. The
[main README](README.md#credits) lists everyone else.
