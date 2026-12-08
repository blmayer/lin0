#!/bin/sh
# Capture the working IPA v2.6L / data-call state from LineageOS on sanders.
# Run on the host with the phone booted into LineageOS, mobile data ON,
# and "Rooted debugging" enabled (adb root).
# usage: sh lineage-capture.sh [outdir]
set -u
out=${1:-lineage-capture-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$out"

adb root >/dev/null 2>&1
adb wait-for-device

sh_() { adb shell "$@" 2>&1; }

# Downstream IPA v2 debugfs (drivers/platform/msm/ipa/ipa_v2/ipa_debugfs.c).
sh_ 'mount -t debugfs none /sys/kernel/debug 2>/dev/null; ls /sys/kernel/debug/ipa' > "$out/ipa-files.txt"
for f in gen_reg ep_reg holb hdr proc_ctx ip4_rt ip6_rt ip4_flt ip6_flt \
	stats wstats dbg_cnt msg rm_stats active_clients; do
	sh_ "cat /sys/kernel/debug/ipa/$f" > "$out/ipa-$f.txt"
done

# Interfaces and counters while the call is up.
sh_ 'ip -s link; ip -6 addr; ip -6 route; cat /proc/net/dev' > "$out/net.txt"
sh_ 'getprop | grep -iE "data|netmgr|rmnet|ipa|radio"' > "$out/props.txt"

# Kernel and userspace logs for the data call.
sh_ 'dmesg' > "$out/dmesg.txt"
adb logcat -b all -d > "$out/logcat-all.txt" 2>&1
grep -iE "netmgr|dsi_|qdp|dpm|wda|wds|qmi|rmnet|ipa|dataservice" \
	"$out/logcat-all.txt" > "$out/logcat-data.txt"

# Ping while the endpoint registers are sampled, to see pipe 8 under load.
sh_ 'ping6 -c 5 2001:4860:4860::8888' > "$out/ping.txt"
sh_ 'cat /sys/kernel/debug/ipa/ep_reg' > "$out/ipa-ep_reg-after-ping.txt"
sh_ 'cat /sys/kernel/debug/ipa/stats' > "$out/ipa-stats-after-ping.txt"

echo "saved in $out"
ls -la "$out"
