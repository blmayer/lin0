#!/bin/sh
# Read-only dump of IPA endpoint config and AP BAM pipes 2..5.
# Do not extend to BAM pipes 6..9: reading them stalls the bus.
I=0x07940000
B=0x07904000
h() { printf '%x' "$1"; }
rd() { peek $(printf '0x%x' $(( $1 ))) 1 | cut -d' ' -f2; }
echo "== IPA route $(rd $I+0x44) shared_mem $(rd $I+0x50)"
echo "ep  ctrl     cfg      hdr      hdr_ext  mdmask   mode     aggr     holb_en  holb_tm  deaggr   status"
for n in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
	line="$n"
	for o in 0x70 0xc0 0x170 0x1c0 0x220 0x2c0 0x320 0x3c0 0x420 0x470 0x4c0; do
		line="$line $(rd $I+$o+4*$n)"
	done
	echo "$line"
done
echo "== BAM ctrl $(rd $B) trshld $(rd $B+0x8) irq_stts $(rd $B+0x14) irq_en $(rd $B+0x1c) cnfg $(rd $B+0x7c) rev $(rd $B+0x1000) npipes $(rd $B+0x1008)"
echo "== BAM ee0 srcs $(rd $B+0x3000) msk $(rd $B+0x3004) srcs $(rd $B+0x3010) msk $(rd $B+0x3014) unmasked $(rd $B+0x3018)"
for p in 2 3 4 5; do
	a=$(( B + 0x13000 + p * 0x1000 ))
	echo "== pipe $p ctrl..: $(peek $(printf '0x%x' $a) 12 | tr '\n' ' ' | cut -c1-400)"
	echo "== pipe $p 0x800.: $(peek $(printf '0x%x' $((a + 0x800))) 16 | tr '\n' ' ' | cut -c1-400)"
done
