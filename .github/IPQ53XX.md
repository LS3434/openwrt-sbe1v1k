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
- **Switch tag:** the switch uses the plain 2-byte Atheros header. r33bnet's
  4-byte one needs PPE virtual ports with the numbers that the Wi-Fi offload
  uses here. With the plain header, all received Ethernet traffic arrives on
  one CPU core, so expect routing to be slower than in his tree.
- **0606** no longer lets the kernel switch the clock output off on boards that
  do not use it.
- **0607** goes back to an older SPI-NAND page sequence. It also changes the
  driver for the GL-BE6500, which has the same kind of flash.

### What is missing for hardware offload

The PPE cannot offload traffic to or from the switch ports yet. It handles
switches that mark frames with ordinary VLAN tags (`tag_8021q`), like the
Realtek switch in the GL.iNet routers. The QCA8386 driver only knows the
Atheros header. Next steps:

1. Boot it and check Ethernet, Wi-Fi and installing.
2. Add `tag_8021q` to the QCA8386 driver.
3. Try hardware NAT, then PPPoE and Direct Switch.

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
- **Kamil Bienkiewicz** wrote the checksum fallback (0600).
- **[JiaY-shi](https://github.com/JiaY-shi)** wrote the IPQ53xx support this
  builds on.

The port to this tree was made with **Claude**, an AI model by Anthropic. The
[main README](README.md#credits) lists everyone else.
