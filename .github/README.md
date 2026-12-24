# OpenWrt for the Spectrum / Askey SBE1V1K

OpenWrt with working hardware offload on the SBE1V1K (Qualcomm IPQ9570,
3x QCN9274, 10G WAN port): NAT, PPPoE, VLAN and Wi-Fi.

This is a personal test tree, not an official OpenWrt release.

## Test results

Kernel 6.18, 1000/300 Mbit/s line, PPPoE on VLAN 35, hardware offload on:

| Test | Result |
|---|---|
| Wired download, PPPoE on VLAN 35 | CPU load about 0% (core 0 at 98% without offload, 939 Mbit/s) |
| 5 GHz Wi-Fi download, 160 MHz, PPPoE on VLAN 35 | 1038 Mbit/s |
| 5 GHz Wi-Fi download, 160 MHz, DHCP | 929 Mbit/s, core 0 at 20-30% |
| PPPoE reconnect with offload on | Works |

Not tested yet: offload on 2.4 GHz and 6 GHz, IPv6, and running for many days.

## Turn on hardware offload

Both options are needed. With only the second one, everything still goes
through the CPU.

```sh
uci set firewall.@defaults[0].flow_offloading='1'
uci set firewall.@defaults[0].flow_offloading_hw='1'
uci commit firewall
/etc/init.d/firewall restart
```

To check it, start a download and look at the flow table and its counters:

```sh
nft list flowtables
head /sys/kernel/debug/ppe/flows
```

If something misbehaves, set `flow_offloading_hw` to `0` first.

## Build

`baseline/feeds.conf` holds the exact package feed versions and
`baseline/config` the package selection of the tested image.

```sh
cp baseline/feeds.conf feeds.conf
./scripts/feeds update -a
./scripts/feeds install -a
cp baseline/config .config
make defconfig
make -j$(nproc)
```

## What is in here

Based on [JiaY-shi/openwrt](https://github.com/JiaY-shi/openwrt), branch
`flint3e-support`, commit
[`88995ee2f11e`](https://github.com/JiaY-shi/openwrt/commit/88995ee2f11e1821667b416fa0a6814dd459cc93).

Patches added or changed on top of it:

| Patch | Author | Subject |
|---|---|---|
| [400](../package/kernel/mac80211/patches/ath12k/400-wifi-ath12k-set-per-radio-MAC-address-from-DT.patch) | see file | 400-wifi-ath12k-set-per-radio-MAC-address-from-DT.patch |
| [701](../package/kernel/mac80211/patches/ath12k/701-wifi-ath12k-support-memory-type-10.patch) | see file | 701-wifi-ath12k-support-memory-type-10.patch |
| [907](../package/kernel/mac80211/patches/ath12k/907-wifi-ath12k-handle-empty-regulatory-events.patch) | see file | wifi: ath12k: handle empty regulatory events |
| [910](../package/kernel/mac80211/patches/ath12k/910-wifi-ath12k-limit-WMI-endpoints-to-QMI-PHY-count.patch) | see file | 910-wifi-ath12k-limit-WMI-endpoints-to-QMI-PHY-count.patch |
| [743](../target/linux/generic/hack-6.18/743-net-phy-realtek-add-rtl826x-led-support.patch) | see file | 743-net-phy-realtek-add-rtl826x-led-support.patch |
| [0547](../target/linux/qualcommbe/patches-6.18/0547-net-ethernet-qualcomm-edma-close-the-Tx-queue-stop-wake-races.patch) | Manas Maheshwari | net: ethernet: qualcomm: edma: close the Tx queue stop/wake races |
| [0548](../target/linux/qualcommbe/patches-6.18/0548-net-ethernet-qualcomm-edma-spread-Tx-completion-ring-interrupts-over-cores.patch) | Christopher Griffin | net: ethernet: qualcomm: edma: spread Tx completion ring interrupts over the cores |
| [0549](../target/linux/qualcommbe/patches-6.18/0549-regulator-qcom_smd-fix-MP5496-supply-names.patch) | Gabor Juhos | regulator: qcom_smd: change MP5496 supply names |
| [0550](../target/linux/qualcommbe/patches-6.18/0550-net-ethernet-qualcomm-ppe-keep-the-VLAN-tag-of-punted-uplink-frames.patch) | Robin L | net: ethernet: qualcomm: ppe: keep the uplink VLAN tag towards the CPU |
| [0551](../target/linux/qualcommbe/patches-6.18/0551-net-ethernet-qualcomm-ppe-set-the-network-header-of-virtual-port-frames.patch) | see file | net: ethernet: qualcomm: ppe: set the network header of virtual port frames |
| [0552](../target/linux/qualcommbe/patches-6.18/0552-net-ethernet-qualcomm-ppe-allow-VLAN-tags-in-port-MTU.patch) | Robin L | net: ethernet: qualcomm: ppe: allow VLAN tags in the egress frame limit |
| [0553](../target/linux/qualcommbe/patches-6.18/0553-net-ethernet-qualcomm-ppe-set-frame-limits-at-port-creation.patch) | Robin L | net: ethernet: qualcomm: ppe: set frame limits at port creation |
| [0554](../target/linux/qualcommbe/patches-6.18/0554-net-ethernet-qualcomm-ppe-untag-VLAN-uplink-frames-for-virtual-ports.patch) | see file | net: ethernet: qualcomm: ppe: untag VLAN uplink frames for virtual ports |
| [0555](../target/linux/qualcommbe/patches-6.18/0555-net-ethernet-qualcomm-ppe-account-for-PPPoE-in-flow-path-MTU.patch) | see file | net: ethernet: qualcomm: ppe: account for the PPPoE header in the flow path MTU |

## Credits

- [JiaY-shi](https://github.com/JiaY-shi/openwrt): the PPE and Wi-Fi offload
  work and the base of this tree.
- Robin L: the PPPoE over VLAN and frame limit fixes (0550, 0552, 0553), from
  [openwrt/openwrt PR #24178](https://github.com/openwrt/openwrt/pull/24178#issuecomment-7966646183).
- [OneNAS-space](https://github.com/OneNAS-space/Askey_Spectrum_SBE1V1K):
  SBE1V1K board changes and patches.
- 0551, 0554 and 0555 were written for this tree with help from Claude (AI).

OpenWrt is licensed under GPL-2.0. The general OpenWrt README is
[here](../README.md).
