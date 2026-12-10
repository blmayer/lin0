# Sanders

Moto G5s Plus (XT1802, sanders). The kernel is msm8953-mainline 7.3
(`barni2000/7.3/develop`) plus `patches/linux-sanders-*.patch`; see the
top-level Makefile (`make sanders`). The old 7.2 IPA driver and the
Qualcomm reference it was ported from are in git history (removed after
commit 516e78c).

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
(`qcom-smbchg-usb`). `panel-status` picks supplies by type.

## Userspace

`make sanders-root` installs these onto the root image:

- `init` is PID 1. It brings up the USB gadget (ECM before ACM, usb0
  `10.42.0.2/24`), Dropbear, and the Wi-Fi modules, and starts
  `ipa-session` 20 s after boot (touch `/etc/no-mobile-data` to keep the
  modem off). The foreground process is `panel-status`. Do not kill it.
- `panel-status` redraws `/dev/tty0` every 5 seconds: kernel, battery,
  temperatures, Wi-Fi, modem, network, APN, signal, IPv6, rate, USB.
  The network lines come from `/run/modem.status`.
- `modem-start` mounts fsg and persist, loads `rmtfs_mem`, `rmnet`,
  `ipa2-lite` and `qcom_q6v5_mss`, starts `tqftpserv` and `rmtfs`, then
  starts remoteproc `4080000`.
- `ipa-session` brings mobile data up: `modem-start`, `rmnet_ipa0` up,
  `qmi-online`, then `qmi-wds6` (QMAP) for the IPv6 call on `rmnet0`.
  It then stays in the background: it refreshes `/run/modem.status`
  every 15 s and dials again (15 s backoff, doubling to 5 min) when the
  call ends; if the modem crashed and did not recover it starts it.
  `ipa-session stop` ends it and the call. Log:
  `/var/log/ipa-session.log`.
- `/src/qmi-online.c`, `/src/qmi-wds6.c` and `/src/ifaddr.c` are built
  with `tcc` by `ipa-session` the first time.

`qmi-online` opens the USIM and puts the modem online. `qmi-online panel`
only reads: carrier, radio, registration and LTE signal.
`qmi-wds6` is the IPv6-only WDS client for APN `zap.vivo.com.br`. A
forked holder keeps the call (`/run/qmi-wds6.pid`). Every 5 s it asks
the modem for the call state and ends when the network has dropped the
call or the modem stops answering; it then deletes `rmnet0` so nothing
looks connected. A call can also stay "connected" while no traffic
moves: every 3 minutes the holder compares rmnet0's sent packets with
the modem's `tx_ok`/`rx_ok`, and ends the call as stalled when 10 or more
packets never reached the modem, or the modem sent 10 or more and got
nothing back (an idle link moves none of them). After two stalls in a
row `ipa-session` restarts the modem before dialing. Every 60 s, or when the modem flags reconfiguration,
it re-reads the address and swaps it on `rmnet0` if the prefix changed
(the modem makes up a new interface ID on every query, so that part is
ignored). The
kernel takes routes from router advertisements on `rmnet0`
(`accept_ra=2`) but makes no SLAAC address (`autoconf=0`): the modem's
address is the only global one, so the panel, DNS and the logs agree. Events go to
`/var/log/wds6-events.txt`, counters to `/var/log/wds-stats.txt`
(one line, rewritten). Its DPM
Open Port sends only the hardware data port, as ModemManager does; the
stock netmgr form (`QMI_DPM_FULL=1`) makes the modem drop uplink.
`ifaddr IFACE 4|6` prints an address: toybox `ip` fails with "Invalid
link" on every listing once an rmnet link exists (fixed by
`patches/toybox-0002-ip-unknown-link-type.patch`, sent upstream).
`ifaddr -w SECS IFACE 4|6` first waits for an address change on the
interface (rtnetlink, no polling) or SECS seconds.

## Clock and web server

There is no RTC: the phone boots at 1970, and every TLS certificate
looks expired until the clock is set. `ipa-session` runs `sntp`
(`sntp.c`, one SNTP query, IPv6 or IPv4) as soon as the call is up and
then hourly; log in `/var/log/sntp.log`.

servrian runs as `lebenswelt` with TLS on port 2000. `portfwd`
(`portfwd.c`) binds 443 as root, drops to `lebenswelt`, and relays each
connection to `[::1]:2000` (init brings `lo` up for that). The kernel
has no REDIRECT target and the phone has no nft/iptables, so the relay
is in userspace; servrian sees clients as `::1`. Init lets the
`lebenswelt` group read `/etc/letsencrypt/{archive,live}`.

dovel (SMTP, config and hooks in `~lebenswelt/.config/dovel`) runs the
same way on 2525, with portfwd relaying 25 to it. Outbound mail is
DKIM-signed by the `pre-send-terminal.pink` hook (`dkim-sign`, selector
`default`, `~/dkim.priv`); SMTP AUTH is the `auth-DOMAIN` hook.

lebenswelt's services start from its crontab, not from init: servrian,
dovel and the SMS watcher each have a once-a-minute line that starts
the service unless `pgrep -x -u lebenswelt NAME` finds it, so they come
up within a minute of boot and again after a crash.
`update-dns.sh watch` is a loop: it updates DNS, then waits in
`ifaddr -w 60 rmnet0 6` for the next address change (each redial brings
a new prefix) or a minute, and updates again. Its crontab line runs every
minute; a copy that finds the loop in `/tmp/update-dns.pid` exits. (A
`pgrep -f` check cannot work there: the pattern also matches the cron
`sh -c` that holds the command line.) After adding the new records, the
script deletes every other AAAA and SPF record, so a run cut off by a
dropped call leaves nothing stale. Init
only does root's part: portfwd and the key permissions. Two toybox crond
details:

- It skips `@reboot` lines.
- It reloads only when `/var/spool/cron/crontabs` (the directory) changes;
  after editing a crontab in place, `touch` the directory.
- Each job runs in `sh -c`, which waits for the command; `exec` replaces
  it with the service, or an idle shell stays behind as its parent.

The crontab sets `HOME=/home/lebenswelt`: the jobs saw `HOME=/` without
it, which breaks dovel (config through `$HOME`) and the SMS watcher.

## SMS

`qmi-sms` (`qmi-sms.c`) talks to the modem's messaging service (WMS):

```sh
qmi-sms watch                 # wait for messages, save each as it arrives
qmi-sms list                  # everything stored on the SIM and the modem
qmi-sms send +5511... 'text'  # UTF-8; long texts go out in parts
qmi-sms fetch DIR             # save stored messages, delete them on the modem
qmi-sms routes                # where incoming messages go
```

Receiving is event-driven, as ModemManager does it. The modem's default
routes handed incoming messages to a listening client and stored
nothing, so `ipa-session` runs `qmi-sms store` (store on the modem,
notify) once per boot. `qmi-sms watch` runs as `lebenswelt` from its
crontab, a line that starts it every minute unless it is already
running (toybox crond skips `@reboot` lines, so this also covers boot):

```
* * * * * cd /home/lebenswelt && pgrep -x -u lebenswelt qmi-sms >/dev/null || exec .local/bin/qmi-sms watch >> log/sms.log 2>&1
```

The watcher registers for the WMS Event Report (new message indication), fetches
whatever is already stored, and then sleeps until the modem announces a
message, which it saves and deletes from the modem. Every 15 minutes it
looks anyway; if the modem stops answering it exits and cron starts it
again.

Each message is one file in `$XDG_DATA_HOME/sms/new`, i.e.
`~lebenswelt/.local/share/sms/new` (`From:`, `Date:`, optional `Part:`,
then the text). The status screen counts them; move them elsewhere once
read. Log: `~lebenswelt/log/sms.log`. Calls are not supported.

## Debugging

`peek.c`/`poke.c` read and write `/dev/mem`; `ipa-regdump.sh` dumps IPA
registers; `qmap-send.c` sends one raw QMAP frame; `lineage-capture.sh`
captures IPA state from LineageOS over adb.
