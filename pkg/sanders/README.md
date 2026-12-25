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
- The `simple-framebuffer` node lists `lab` and `ibb` as supplies, so
  simpledrm holds the ±5.5 V panel bias. With nothing claiming it, the
  unused-regulator cleanup turned it off about 30 seconds after boot.
- The modem firmware and the WCNSS NV file are looked up under
  `/lib/firmware/qcom/msm8953/motorola/sanders/` (potter's layout). On the
  phone those are symlinks to `qcom/msm8953/` and `wlan/prima/`.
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
- `panel-status` draws `/dev/tty0` once, then updates changing
  values every second. The log region scrolls when a new line is
  written. Short facts
  (battery, uptime, temperatures, Wi-Fi, cpu, memory) share lines.
  Under that, ten lines of `lebenswelt` processes, then the last
  lines of `/var/log/panel.log`. Each program appends there as it
  goes, with `[name]` at the start of the line. The network lines come from `/run/modem.status`.
- `modem-start` mounts fsg and persist, loads `rmtfs_mem`, `rmnet`,
  `ipa2-lite` and `qcom_q6v5_mss`, starts `tqftpserv` and `rmtfs`, then
  starts remoteproc `4080000`.
- `ipa-session` brings mobile data up: `modem-start`, `rmnet_ipa0` up,
  `qmi-online`, `modem-addr`, then `modem` for the call in `/etc/modem`.
  It then stays in the background: it refreshes `/run/modem.status`
  every 15 s and dials again (15 s backoff, doubling to 5 min) when the
  call ends; if the modem crashed and did not recover it starts it.
  `ipa-session stop` ends it and the call. Log:
  `/var/log/ipa-session.log`.
- `/src/qmi-online.c`, `/src/qmi-wds6.c`, `/src/qmi-sms.c`,
  `/src/modem-addr.c` and `/src/ifaddr.c` are built with `tcc` by
  `ipa-session` the first time. `modem` is `qmi-wds6.c` and `qmi-sms.c`
  linked together.

`/etc/modem` is the configuration (`modem.example` shows the lines).
It names the user, the SIM AID, and one data call: APN, `family 6`,
interface, mux, subscription, and the parent interface. The APN and
AID for this phone are not in this tree.

`qmi-online` reads `aid` from that file, opens the USIM and puts the
modem online. `qmi-online panel` only reads: carrier, radio,
registration and LTE signal. `modem-addr` is root. It listens on
`/run/modem-addr.sock` and installs or removes the `rmnet` interface,
the address, the route and `/etc/resolv.conf`. `/bin/modem` is root. After the address is on
the interface it runs the `before-user` command from `/etc/modem`
(this phone: `/bin/sntp`), then becomes the configured user. It opens
the WDS and WMS sockets and asks `modem-addr`
when the address changes. A forked holder keeps the call
(`/run/modem/pid`). Every 5 s it asks the modem for the call state and
also waits on the text socket; it ends the call when the network has
dropped it or the modem stops answering, then deletes the interface.
A call can also stay "connected" while no traffic moves: every 3
minutes the holder compares the interface's sent packets with the
modem's `tx_ok`/`rx_ok`, and ends the call as stalled when 10 or more
packets never reached the modem, or the modem sent 10 or more and got
nothing back (an idle link moves none of them). After two stalls in a
row `ipa-session` restarts the modem before dialing. Every 60 s, or
when the modem flags reconfiguration, it re-reads the address and
swaps it if the address changed, including a new address in the same
prefix. The kernel takes routes from
router advertisements (`accept_ra=2`) but makes no SLAAC address
(`autoconf=0`). Each event is a line in `/run/modem/events`. The
holder runs `$HOME/.config/qmi/hooks/<name>` as the configured user.
An indication hook (`wds`, `wms`) runs first; if it is missing or
exits 0, the named hook runs (`call-up`, `call-down`, `ip-changed`,
`stalled`, `sms`). The line is the argument. `HOME`, `USER`,
`XDG_CONFIG_HOME` and `MODEM_EVENT` are set; `MODEM_IFACE` is
`rmnet0`. Stdout is discarded. The exit status is appended to the
line; a hook still running after 120 s is killed. The interface is
still there for a `call-down` hook. Counters go to `/run/modem/stats`
(one line, rewritten). Its DPM
Open Port sends only the hardware data port, as ModemManager does; the
stock netmgr form (`QMI_DPM_FULL=1`) makes the modem drop uplink.
`ifaddr IFACE 4|6` prints an address: toybox `ip` fails with "Invalid
link" on every listing once an rmnet link exists (fixed by
`patches/toybox-0002-ip-unknown-link-type.patch`, sent upstream).
`ifaddr -w SECS IFACE 4|6` blocks on rtnetlink until an address change
on that interface, or SECS seconds. It does not poll. DNS does not
call it.

## Clock and web server

There is no RTC: the phone boots at 1970, and every TLS certificate
looks expired until the clock is set. `ipa-session` runs `sntp`
(`sntp.c`, one SNTP query, IPv6 or IPv4) as soon as the call is up and
then hourly; log in `/var/log/sntp.log`. The `call-up` hook's DNS
update runs before that and fails the certificate check. After `sntp`
moves the clock, `ipa-session` runs `update-dns.sh` as the modem user.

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
up within a minute of boot and again after a crash. DNS is not one of
them; the call hooks run `update-dns.sh`. After adding the new records,
the script deletes every other AAAA and SPF record, so a run cut off by
a dropped call leaves nothing stale. Init
only does root's part: portfwd and the key permissions. Two toybox crond
details:

- It skips `@reboot` lines.
- It reloads only when `/var/spool/cron/crontabs` (the directory) changes;
  after editing a crontab in place, `touch` the directory.
- Each job runs in `sh -c`, which waits for the command; `exec` replaces
  it with the service, or an idle shell stays behind as its parent.

Each crontab line starts with `export HOME=/home/lebenswelt && cd $HOME`.
Toybox 0.8.11 crond does not set `HOME` (jobs inherit crond's, `/` from
init), and a `HOME=` variable line keeps the line's newline in the value,
so dovel looked for `/home/lebenswelt\n/.config/dovel` and died at every
start. dovel (config through `$HOME`) needs it. The text listener does not:
it is inside `modem`.

## SMS

`qmi-sms` (`qmi-sms.c`) talks to the modem's messaging service (WMS):

```sh
qmi-sms list                  # everything stored on the SIM and the modem
qmi-sms send +5511... 'text'  # UTF-8; long texts go out in parts
qmi-sms fetch DIR             # save stored messages, delete them on the modem
qmi-sms routes                # where incoming messages go
```

Receiving is event-driven. The modem's default routes handed incoming
messages to a listening client and stored nothing, so `ipa-session`
runs `qmi-sms store` (store on the modem, notify) once per boot.
`modem` is the listener: the same process that holds the data call
also holds the WMS socket, between its 5-second call checks. `modem`
and `qmi-sms` run as the user from `/etc/modem` and are installed in
that user's `~/.local/bin`. Each new message runs the `wms` hook if
it exists, and when that exits 0 (or the file is absent) starts
`~/.config/qmi/hooks/sms` without waiting, so the next part can be
saved while the hook answers. A text the network delivers twice (same sender,
service centre time, part and text, about a minute apart; the first
copy was already deleted) is not saved again, and the hook is not
started for it. Store-and-notify is supposed to make the modem
acknowledge the network; this modem still gets that resend. If the
modem stops answering, `modem` exits and `ipa-session` dials again.

Each message is one file in `$XDG_DATA_HOME/sms/new`, i.e.
`~lebenswelt/.local/share/sms/new` (`From:`, `Date:`, optional `Part:`,
then the text). The status screen counts them; move them elsewhere once
read. Log: `~lebenswelt/log/sms.log`. Calls are not supported.

## Debugging

`peek.c`/`poke.c` read and write `/dev/mem`; `ipa-regdump.sh` dumps IPA
registers; `qmap-send.c` sends one raw QMAP frame; `lineage-capture.sh`
captures IPA state from LineageOS over adb.
