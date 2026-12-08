# Sanders

Moto G5s Plus (XT1802, sanders). The kernel is msm8953-mainline 7.3
(`barni2000/7.3/develop`) plus `patches/linux-sanders-*.patch`; see the
top-level Makefile (`make sanders`). `linux/`, `ipa/` and `caf/` here are
the old 7.2 tree, the old IPA driver and the Qualcomm reference, kept
for history only.

Do not fastboot-flash `boot`, `recovery`, or `userdata`. Those first two
hold lk2nd. Copy `Image.gz`, the DTB, and modules over SSH or serial onto
`/boot` and `/lib/modules`. Write to a temporary name, then `mv`.

## Display

- Command line has `msm.modeset=0 clk_ignore_unused`, so Linux keeps the
  bootloader's picture (kernel DSI modeset draws vertical stripes).
- `&lab` and `&ibb` are `regulator-always-on`. Nothing claims the ±5.5 V
  panel bias with modeset off, and the unused-regulator cleanup turned it
  off about 30 seconds after boot.
- WLED is enabled (`default-brightness 512`), so the backlight stays on
  and `/sys/class/backlight` exists.
- The Tianma and BOE panel drivers are patch 0003.

## Battery

On 7.3 the in-tree `pmi8994_fg` and `qcom-smbchg` drivers report the
battery (`/sys/class/power_supply/qcom-battery`) and charger
(`qcom-smbchg-usb`). `panel-status` picks supplies by type. The old
`qcom-pmi8996-battery.c` is only for the 7.2 tree
(`patches/sanders-7.2/`).

## Userspace

`make sanders-root` installs these onto the root image:

- `init` is PID 1. It brings up the USB gadget (ECM before ACM, usb0
  `10.42.0.2/24`), Dropbear, and the Wi-Fi modules. It does not start
  the modem. The foreground process is `panel-status`. Do not kill it.
- `panel-status` redraws `/dev/tty0` every 5 seconds: kernel, battery,
  temperatures, Wi-Fi, modem, network, APN, signal, IPv6, rate, USB.
  The network lines come from `/run/modem.status`.
- `modem-start` mounts fsg and persist, loads `rmtfs_mem`, `rmnet`,
  `ipa2-lite` and `qcom_q6v5_mss`, starts `tqftpserv` and `rmtfs`, then
  starts remoteproc `4080000`.
- `ipa-session` brings mobile data up: `modem-start`, `rmnet_ipa0` up,
  `qmi-online`, then `qmi-wds6` (QMAP) for the IPv6 call on `rmnet0`.
  It refreshes `/run/modem.status` every 15 s while `rmnet0` exists.
- `/src/qmi-online.c`, `/src/qmi-wds6.c` and `/src/ifaddr.c` are built
  with `tcc` by `ipa-session` the first time.

`qmi-online` opens the USIM and puts the modem online. `qmi-online panel`
only reads: carrier, radio, registration and LTE signal.
`qmi-wds6` is the IPv6-only WDS client for APN `zap.vivo.com.br`. Its DPM
Open Port sends only the hardware data port, as ModemManager does; the
stock netmgr form (`QMI_DPM_FULL=1`) makes the modem drop uplink.
`ifaddr IFACE 4|6` prints an address: toybox `ip` fails with "Invalid
link" on every listing once an rmnet link exists.

## Debugging

`peek.c`/`poke.c` read and write `/dev/mem`; `ipa-regdump.sh` dumps IPA
registers; `qmap-send.c` sends one raw QMAP frame; `lineage-capture.sh`
captures IPA state from LineageOS over adb.
