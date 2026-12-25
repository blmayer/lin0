# lin0 — file prerequisites, literal paths, no stamps
#
#   make                 # host arch -> rootfs-<arch>.tar.gz
#   make radxacm5io      # rootfs tarball + hybrid image
#   make list | help | clean | distclean

SHELL := /bin/sh
.SHELLFLAGS := -ec

MUSLVER    := 1.2.6
LINUXVER   := 7.3.8
MAKEVER    := 4.4.1
MKSHVER    := R59c
BEARSSLVER  := 0.6
LIBTLS_BEARSSL_MAJOR := 33

MUSLURL    := https://musl.libc.org/releases/musl-$(MUSLVER).tar.gz
LINUXURL   := https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$(LINUXVER).tar.xz
# All kernel.org platforms build the same stable release.
GENERIC_LINUXVER := $(LINUXVER)
GENERIC_LINUXURL := https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$(GENERIC_LINUXVER).tar.xz
TCCURL     := https://repo.or.cz/tinycc.git
TOYBOXURL  := https://github.com/landley/toybox.git
MKSHURL    := http://www.mirbsd.org/MirOS/dist/mir/mksh/mksh-$(MKSHVER).tgz
MAKEURL    := https://ftp.gnu.org/gnu/make/make-$(MAKEVER).tar.gz
BEARSSLURL := https://bearssl.org/bearssl-$(BEARSSLVER).tar.gz
LIBTLS_BEARSSL_URL := https://github.com/michaelforney/libtls-bearssl.git
REGDBURL   := https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git/plain
CACERT_URL := https://curl.se/ca/cacert-2026-10-20.pem
# Mozilla CA bundle via curl.se (mk-ca-bundle). Bump with the file.
CACERT_SHA256 := 796f1389bfea13c0ed78f663b765baaff54a508e5483786bd6ece73c5e3e3cbe
TLS_CFLAGS := -Os -fPIC -ffunction-sections -fdata-sections \
	-fno-asynchronous-unwind-tables -fno-unwind-tables
ROOTFS_LIBBEARSSL := rootfs/lib/libbearssl.so.$(BEARSSLVER)
ROOTFS_LIBTLS := rootfs/lib/libtls.so.$(LIBTLS_BEARSSL_MAJOR)
ROOTFS_TLS_LIBS := $(ROOTFS_LIBBEARSSL) $(ROOTFS_LIBTLS)
ROOTFS_TLS_HDRS := rootfs/include/tls.h rootfs/include/bearssl.h

# Platforms that have configs/<name>-{linux,toybox}.config
PLATFORMS  := x86_64 x86_64-generic hpelitedesk pinebookpro rpi3bplus rpi-cm5io m1mac rpizero radxacm5io sanders
AARCH64_PLATS := radxacm5io rpi3bplus pinebookpro rpi-cm5io m1mac

HOST_ARCH := $(shell uname -m)
ifeq ($(HOST_ARCH),arm64)
  HOST_ARCH := aarch64
endif
HOST_OS := $(shell uname -s)

PLATFORM ?= $(HOST_ARCH)

export outdir := $(CURDIR)/rootfs
export PLATFORM

RADXA_LINUXVER   ?= master
RADXA_P3_MB      ?= 384
RADXA_P3_LBA     := 679936
RADXA_DTB        := rk3588s-radxa-cm5-io.dtb
RADXA_OFFICIAL   ?= build/official-radxa-inspect/radxa-cm5-io_bookworm_cli_b3.output.img
RADXA_BUILDER    := lin0-radxacm5io-builder:latest
RADXA_ROOT_LABEL := lin0root
RADXA_ROOT_UUID  := a1ce5ba1-b0fe-43c3-b85c-eca170319b83
RADXA_CMN        := console=tty0 rootwait rw init=/bin/init

# Sanders kernel is msm8953-mainline (mainline 7.3 plus msm8953 work,
# including the ipa2-lite IPA v2.6L driver) plus patches/linux-sanders-*.patch:
#   git clone --depth 1 -b $(SANDERS_LINUX_BRANCH) $(SANDERS_LINUX_GIT) ../msm8953-linux
# Set SANDERS_IMAGE/SANDERS_DTB/SANDERS_MODULES to pack images from an
# already built tree.
SANDERS_LINUX_GIT    := https://github.com/msm8953-mainline/linux
SANDERS_LINUX_BRANCH := barni2000/7.3/develop
SANDERS_LINUX_SRC ?= $(CURDIR)/../msm8953-linux
SANDERS_CROSS     ?= aarch64-linux-gnu-
SANDERS_DTB_NAME  := msm8953-motorola-sanders.dtb
SANDERS_RELEASE   ?= 7.3.0
# Modules init and modem-start load; everything else is built in.
# Audio is the sanders QDSP6 card (snd-soc-apq8016-sbc) plus the WCD
# codecs, the ADSP loader, and the Q6 DAIs that card links to.
SANDERS_KOS := drivers/remoteproc/qcom_pil_info.ko \
	drivers/remoteproc/qcom_common.ko \
	drivers/remoteproc/qcom_q6v5.ko \
	drivers/remoteproc/qcom_wcnss_pil.ko \
	drivers/remoteproc/qcom_q6v5_mss.ko \
	drivers/remoteproc/qcom_q6v5_pas.ko \
	drivers/net/wireless/ath/wcn36xx/wcn36xx.ko \
	drivers/soc/qcom/rmtfs_mem.ko \
	drivers/soc/qcom/qcom_pdr_msg.ko \
	drivers/soc/qcom/pdr_interface.ko \
	drivers/soc/qcom/apr.ko \
	drivers/net/ethernet/qualcomm/rmnet/rmnet.ko \
	drivers/net/ipa2-lite/ipa2-lite.ko \
	sound/soc/qcom/qdsp6/snd-q6dsp-common.ko \
	sound/soc/qcom/qdsp6/q6core.ko \
	sound/soc/qcom/qdsp6/q6afe.ko \
	sound/soc/qcom/qdsp6/q6afe-dai.ko \
	sound/soc/qcom/qdsp6/q6afe-clocks.ko \
	sound/soc/qcom/qdsp6/q6adm.ko \
	sound/soc/qcom/qdsp6/q6routing.ko \
	sound/soc/qcom/qdsp6/q6asm.ko \
	sound/soc/qcom/qdsp6/q6asm-dai.ko \
	sound/soc/qcom/qdsp6/snd-q6apm.ko \
	sound/soc/qcom/qdsp6/q6apm-dai.ko \
	sound/soc/qcom/qdsp6/q6apm-lpass-dais.ko \
	sound/soc/qcom/qdsp6/q6prm.ko \
	sound/soc/qcom/qdsp6/q6prm-clocks.ko \
	sound/soc/qcom/qdsp6/q6voice-common.ko \
	sound/soc/qcom/qdsp6/q6mvm.ko \
	sound/soc/qcom/qdsp6/q6cvs.ko \
	sound/soc/qcom/qdsp6/q6cvp.ko \
	sound/soc/qcom/qdsp6/q6voice.ko \
	sound/soc/qcom/qdsp6/q6voice-dai.ko \
	sound/soc/codecs/snd-soc-msm8916-analog.ko \
	sound/soc/codecs/snd-soc-msm8916-digital.ko \
	sound/soc/qcom/snd-soc-lpass-cpu.ko \
	sound/soc/qcom/snd-soc-lpass-platform.ko \
	sound/soc/qcom/snd-soc-lpass-apq8016.ko \
	sound/soc/qcom/snd-soc-qcom-common.ko \
	sound/soc/qcom/snd-soc-apq8016-sbc.ko
SANDERS_PATCHES   := $(sort $(wildcard patches/linux-sanders-*.patch))
SANDERS_ROOT_TAR  := $(firstword $(wildcard www/rootfs-arm64.tar.gz) $(wildcard rootfs-arm64.tar.gz))
SANDERS_CMDLINE   := console=tty0 console=ttyMSM0,115200n8 earlycon ignore_loglevel printk.time=1 printk.devkmsg=on panic=0 msm.modeset=0 clk_ignore_unused fbcon=font:TER16x32 root=/dev/mmcblk0p54 rootwait rw rootfstype=ext4 init=/bin/init

MUSL_ARCH = $(if $(filter $(PLATFORM),$(AARCH64_PLATS)),aarch64,$(if $(filter rpizero,$(PLATFORM)),arm,$(if $(filter hpelitedesk x86_64-generic,$(PLATFORM)),x86_64,$(PLATFORM))))
MUSL_LDSONAME := ld-musl-$(MUSL_ARCH).so.1
ROOTFS_MUSL_LD := rootfs/lib/$(MUSL_LDSONAME)
PLAT_CC := $(CURDIR)/rootfs/bin/musl-gcc
# musl's libc.so is the dynamic linker. Do not bake in ld-musl-$ARCH.so.1.
LIN0_ELFINTERP := /lib/libc.so

TOYBOX_CFLAGS := -Os -fPIE -I$(CURDIR)/rootfs/include $(TLS_CFLAGS)
TOYBOX_LDFLAGS = -pie -L$(CURDIR)/rootfs/lib -Wl,--gc-sections -Wl,-rpath,/lib \
	-ltls -lbearssl -Wl,-dynamic-linker,$(LIN0_ELFINTERP)
TOYBOX_STRIP := strip -s -R .note -R .comment

ETC_SRC := $(shell find etc \( -type f -o -type l \) ! -path 'etc/ssl/*')
ROOTFS_ETC_SSL := rootfs/etc/ssl/cert.pem rootfs/etc/ssl/certs/ca-certificates.crt
ROOTFS_ETC := $(patsubst etc/%,rootfs/etc/%,$(ETC_SRC)) $(ROOTFS_ETC_SSL)

INIT_COMMON := rootfs/bin/toybox $(ROOTFS_MUSL_LD) $(ROOTFS_TLS_LIBS) $(ROOTFS_ETC)
INIT_DEPS = rootfs/bin/tcc rootfs/bin/cc $(INIT_COMMON)
ifeq ($(PLATFORM),radxacm5io)
  INIT_DEPS += rootfs/boot/Image
endif

# --- copy rules (repo file -> rootfs file) ----------------------------------

rootfs/etc/%: etc/%
	mkdir -p $(dir $@)
	rm -f $@
	cp -P $< $@

# CA bundle from curl.se (Mozilla certdata); not copied from etc/ssl.
build/cacert.pem:
	mkdir -p build
	curl -fsSL "$(CACERT_URL)" -o build/cacert.pem.tmp
	@cd build && printf '%s  %s\n' "$(CACERT_SHA256)" cacert.pem.tmp > cacert.pem.tmp.sha256
	@cd build && { command -v sha256sum >/dev/null && sha256sum -c cacert.pem.tmp.sha256 \
		|| shasum -a 256 -c cacert.pem.tmp.sha256; }
	mv -f build/cacert.pem.tmp build/cacert.pem
	rm -f build/cacert.pem.tmp.sha256

rootfs/etc/ssl/cert.pem rootfs/etc/ssl/certs/ca-certificates.crt: build/cacert.pem
	mkdir -p $(dir $@)
	rm -f $@
	cp build/cacert.pem $@

rootfs/bin/init: init $(INIT_DEPS) | rootfs/home/root
	mkdir -p $(dir $@) rootfs/dev/pts \
		rootfs/proc rootfs/sys rootfs/tmp rootfs/var/run rootfs/run
	chmod 1777 rootfs/tmp
	cp -f $< $@ && chmod +x $@

rootfs/bin/hotplugd: hotplugd
	mkdir -p $(dir $@)
	cp -f $< $@ && chmod +x $@

# Drop-ins: pkg/* -> rootfs/home/root/*. Not part of a platform image.
# `make rootfs-home-pkg` copies them into the unpacked rootfs.
PKG_FILES := $(wildcard pkg/*)
ROOTFS_PKG := $(patsubst pkg/%,rootfs/home/root/%,$(PKG_FILES))

rootfs/home/root/%: pkg/%
	mkdir -p $(dir $@)
	cp -a $< $@

.PHONY: rootfs-home-pkg
rootfs-home-pkg: $(ROOTFS_PKG) | rootfs/home/root

rootfs/home/root:
	mkdir -p $@

# --- sources under build/ ---------------------------------------------------

define fetch_tar
build/$(1):
	mkdir -p build
	curl -fsSL "$(2)" | tar xz -C build
endef
$(eval $(call fetch_tar,musl-$(MUSLVER)/configure,$(MUSLURL)))
$(eval $(call fetch_tar,make-$(MAKEVER)/configure,$(MAKEURL)))
$(eval $(call fetch_tar,mksh/Build.sh,$(MKSHURL)))
$(eval $(call fetch_tar,bearssl-$(BEARSSLVER)/Makefile,$(BEARSSLURL)))

build/linux-$(LINUXVER).tar.xz:
	mkdir -p build
	curl -fsSL -o $@ "$(LINUXURL)"

build/linux-$(LINUXVER)/Makefile: build/linux-$(LINUXVER).tar.xz
	tar xf $< -C build

ifneq ($(GENERIC_LINUXVER),$(LINUXVER))
build/linux-$(GENERIC_LINUXVER).tar.xz:
	mkdir -p build
	curl -fsSL -o $@ "$(GENERIC_LINUXURL)"

build/linux-$(GENERIC_LINUXVER)/Makefile: build/linux-$(GENERIC_LINUXVER).tar.xz
	tar xf $< -C build
endif

define fetch_git
build/$(1)/.git:
	mkdir -p build
	git clone $(2) $(3) build/$(1)
endef
$(eval $(call fetch_git,toybox,,$(TOYBOXURL)))
$(eval $(call fetch_git,libtls-bearssl,--depth=1,$(LIBTLS_BEARSSL_URL)))

build/tinycc/.git:
	rm -rf build/tinycc
	mkdir -p build
	git clone "$(TCCURL)" build/tinycc

$(ROOTFS_LIBBEARSSL) rootfs/include/bearssl.h: build/bearssl-$(BEARSSLVER)/Makefile rootfs/bin/musl-gcc
	@echo "==> bearssl ($(BEARSSLVER))"
	mkdir -p rootfs/lib rootfs/include
	$(MAKE) -C build/bearssl-$(BEARSSLVER) CC=$(PLAT_CC) \
		CFLAGS="-std=c99 -Wall $(TLS_CFLAGS) -I src -I inc" build/libbearssl.a
	rm -rf build/bearssl-so.tmp && mkdir build/bearssl-so.tmp
	(cd build/bearssl-so.tmp && ar x $(CURDIR)/build/bearssl-$(BEARSSLVER)/build/libbearssl.a)
	$(PLAT_CC) -shared -Wl,-soname,libbearssl.so.0 -o $(ROOTFS_LIBBEARSSL) \
		build/bearssl-so.tmp/*.o -Wl,--gc-sections
	rm -rf build/bearssl-so.tmp && $(TOYBOX_STRIP) $(ROOTFS_LIBBEARSSL)
	ln -sfn libbearssl.so.$(BEARSSLVER) rootfs/lib/libbearssl.so.0
	ln -sfn libbearssl.so.0 rootfs/lib/libbearssl.so
	cp -f build/bearssl-$(BEARSSLVER)/inc/*.h rootfs/include/

$(ROOTFS_LIBTLS) rootfs/include/tls.h: build/libtls-bearssl/.git $(ROOTFS_LIBBEARSSL)
	@echo "==> libtls-bearssl"
	$(MAKE) -C build/libtls-bearssl clean >/dev/null 2>&1 || true
	rm -f build/libtls-bearssl/config.mk build/libtls-bearssl/*.o \
		build/libtls-bearssl/compat/*.o build/libtls-bearssl/libtls.a
	printf '%s\n' 'CC=$(PLAT_CC)' \
		'CFLAGS=-Wall $(TLS_CFLAGS) -I. -I$(CURDIR)/rootfs/include -D_GNU_SOURCE -DLIBRESSL_INTERNAL' \
		'LDFLAGS=-L$(CURDIR)/rootfs/lib' 'LDLIBS=-lbearssl' \
		> build/libtls-bearssl/config.mk
	$(MAKE) -C build/libtls-bearssl libtls.a
	mkdir -p rootfs/lib rootfs/include
	rm -rf build/libtls-so.tmp && mkdir build/libtls-so.tmp
	(cd build/libtls-so.tmp && ar x $(CURDIR)/build/libtls-bearssl/libtls.a)
	$(PLAT_CC) -shared -Wl,-soname,libtls.so.$(LIBTLS_BEARSSL_MAJOR) -o $(ROOTFS_LIBTLS) \
		build/libtls-so.tmp/*.o -L$(CURDIR)/rootfs/lib -lbearssl -lpthread -Wl,--gc-sections
	rm -rf build/libtls-so.tmp && $(TOYBOX_STRIP) $(ROOTFS_LIBTLS)
	ln -sfn libtls.so.$(LIBTLS_BEARSSL_MAJOR) rootfs/lib/libtls.so
	cp -f build/libtls-bearssl/tls.h rootfs/include/
	strings $(ROOTFS_LIBTLS) | grep -q '/etc/ssl/cert.pem'

rootfs/lib/firmware/regulatory.db:
	mkdir -p $(dir $@)
	curl -fsSL -o $@ "$(REGDBURL)/regulatory.db"
	curl -fsSL -o $@.p7s "$(REGDBURL)/regulatory.db.p7s"

# --- toolchain pieces in rootfs/ --------------------------------------------

rootfs/lib/libc.so rootfs/bin/musl-gcc: build/musl-$(MUSLVER)/configure
	@echo "==> musl"
	mkdir -p rootfs
	cd build/musl-$(MUSLVER) && ./configure --prefix=$(CURDIR)/rootfs --enable-static
	$(MAKE) -C build/musl-$(MUSLVER)
	$(MAKE) -C build/musl-$(MUSLVER) install

$(ROOTFS_MUSL_LD) rootfs/bin/ldd rootfs/bin/ld: rootfs/lib/libc.so
	mkdir -p rootfs/bin rootfs/lib
	ln -sfn libc.so $(ROOTFS_MUSL_LD)
	rm -f rootfs/lib/ld-linux-$(MUSL_ARCH).so.1
	ln -sf ../lib/libc.so rootfs/bin/ldd
	ln -sf ../lib/libc.so rootfs/bin/ld

# Kernel UAPI lands in rootfs/include via headers_install INSTALL_HDR_PATH=rootfs
# (alongside musl; never staged under usr/ or patched after the fact).
LINUX_HEADERS = rootfs/include/linux/version.h rootfs/include/linux/types.h
BOOT_IMAGE = rootfs/boot/vmlinuz
ifeq ($(PLATFORM),rpizero)
  BOOT_IMAGE = rootfs/boot/kernel.img
else ifeq ($(PLATFORM),radxacm5io)
  BOOT_IMAGE = rootfs/boot/Image
else ifeq ($(PLATFORM),x86_64)
  # Generic arch tarball is userland only (README: arch-only builds have no kernel).
  BOOT_IMAGE :=
endif

LIN0_TOYBOX_PATCHES := $(sort $(wildcard patches/toybox-*.patch))

# Apply lin0 toybox patches once per source tree checkout.
build/toybox/.lin0-patched: build/toybox/.git $(LIN0_TOYBOX_PATCHES)
	for p in $(LIN0_TOYBOX_PATCHES); do \
		patch -d build/toybox -p1 -N < "$$p" || \
		patch -d build/toybox -p1 -R -s --dry-run < "$$p"; \
	done
	touch $@

rootfs/bin/toybox: configs/$(PLATFORM)-toybox.config build/toybox/.lin0-patched \
		rootfs/bin/musl-gcc $(ROOTFS_MUSL_LD) $(LINUX_HEADERS) $(BOOT_IMAGE) \
		$(ROOTFS_TLS_LIBS) $(ROOTFS_TLS_HDRS)
	@echo "==> toybox ($(PLATFORM))"
	-$(MAKE) -C build/toybox distclean
	cd build/toybox && KCONFIG_ALLCONFIG=$(CURDIR)/configs/$(PLATFORM)-toybox.config \
		$(MAKE) allnoconfig
	CC=$(PLAT_CC) STRIP="$(TOYBOX_STRIP)" \
		$(MAKE) -C build/toybox CFLAGS="$(TOYBOX_CFLAGS)" LDFLAGS="$(TOYBOX_LDFLAGS)" toybox
	$(MAKE) -C build/toybox PREFIX=$(CURDIR)/rootfs/bin install_flat
	@if command -v readelf >/dev/null; then \
		! readelf -S $@ | grep -q '\.symtab' || { echo "toybox not stripped" >&2; exit 1; }; \
		readelf -d $@ | grep -q 'libtls\.so' || { echo "toybox missing NEEDED libtls" >&2; exit 1; }; \
		readelf -d $@ | grep -q '\[libc\.so\]' || { echo "toybox missing NEEDED libc.so" >&2; exit 1; }; \
		interp=$$(readelf -l $@ | sed -n 's/.*\[Requesting program interpreter: \(.*\)\]/\1/p'); \
		[ "$$interp" = "$(LIN0_ELFINTERP)" ] || { \
			echo "error: toybox interpreter is '$$interp', expected $(LIN0_ELFINTERP)" >&2; exit 1; }; \
	fi
	@! strings $@ | grep -q GLIBC_ || { echo "toybox linked against glibc" >&2; exit 1; }
	@ls -lh $@ $(ROOTFS_TLS_LIBS)

rootfs/bin/make: rootfs/bin/musl-gcc build/make-$(MAKEVER)/configure
	@echo "==> make"
	cd build/make-$(MAKEVER) && CC=$(PLAT_CC) ./configure --prefix=$(CURDIR)/rootfs \
		--host=x86_64-linux-gnu --target=x86_64-linux-musl
	$(MAKE) -C build/make-$(MAKEVER)
	$(MAKE) -C build/make-$(MAKEVER) install
	$(TOYBOX_STRIP) $@

# Dynamic PIE. PT_INTERP is /lib/libc.so. musl's libc.so is the dynamic
# linker; do not bake in /lib/ld-musl-$ARCH.so.1.
rootfs/bin/sh: rootfs/bin/musl-gcc build/mksh/Build.sh
	@echo "==> mksh (dynamic musl)"
	cd build/mksh && chmod +x Build.sh && \
		CC="$(PLAT_CC)" \
		CFLAGS="-Os -fPIE" \
		LDFLAGS="-pie -Wl,-dynamic-linker,$(LIN0_ELFINTERP)" \
		./Build.sh
	install -c -s -m 555 build/mksh/mksh $@
	mkdir -p rootfs/share/man/man1
	-install -c -m 444 build/mksh/mksh.1 rootfs/share/man/man1/
	@if command -v readelf >/dev/null; then \
		interp=$$(readelf -l $@ | sed -n 's/.*\[Requesting program interpreter: \(.*\)\]/\1/p'); \
		[ "$$interp" = "$(LIN0_ELFINTERP)" ] || { \
			echo "error: mksh interpreter is '$$interp', expected $(LIN0_ELFINTERP)" >&2; exit 1; }; \
		readelf -d $@ | grep -q '\[libc\.so\]' || { \
			echo "error: mksh missing NEEDED libc.so" >&2; exit 1; }; \
		! readelf -d $@ | grep -q 'libc\.so\.6\|ld-linux' || { \
			echo "error: mksh linked against glibc" >&2; exit 1; }; \
	fi

# tcc named tcc (libtool tcc*); cc is a symlink. Dynamic musl only.
# tccdir=/lib/tcc (private: libtcc1 + headers). Never tccdir=/lib (would create /lib/include).
# --config-musl fills elfinterp only when empty, so --elfinterp=/lib/libc.so wins.
TCC_ELFINTERP := $(LIN0_ELFINTERP)
TCC_LDFLAGS := -Wl,-dynamic-linker,$(TCC_ELFINTERP) -L$(CURDIR)/rootfs/lib
rootfs/bin/tcc: rootfs/bin/make rootfs/bin/sh build/tinycc/.git \
		$(LINUX_HEADERS) $(BOOT_IMAGE) rootfs/bin/musl-gcc $(ROOTFS_MUSL_LD) \
		rootfs/lib/libc.so
	@echo "==> tcc (dynamic musl; interp $(TCC_ELFINTERP))"
	$(MAKE) -C build/tinycc distclean >/dev/null 2>&1 || true
	cd build/tinycc && ./configure --prefix=/ \
		--cc="$(PLAT_CC)" \
		--extra-ldflags="$(TCC_LDFLAGS)" \
		--sysincludepaths=/include \
		--libpaths='{B}:/lib' \
		--crtprefix=/lib --tccdir=/lib/tcc \
		--elfinterp=$(TCC_ELFINTERP) \
		--config-bcheck=no --disable-rpath --config-musl
	# configure may force LDFLAGS=-static for *gcc*; override on the make line.
	$(MAKE) -C build/tinycc LDFLAGS='$(TCC_LDFLAGS)' tcc libtcc.a
	$(MAKE) -C build/tinycc/lib \
		XCC="$(CURDIR)/build/tinycc/tcc" \
		XAR="$(CURDIR)/build/tinycc/tcc -ar" \
		XFLAGS="-B$(CURDIR)/build/tinycc -I$(CURDIR)/rootfs/include \
		-I$(CURDIR)/build/tinycc -I$(CURDIR)/build/tinycc/include"
	$(MAKE) -C build/tinycc DESTDIR=$(CURDIR)/rootfs install
	@interp=$$(readelf -l rootfs/bin/tcc | sed -n 's/.*\[Requesting program interpreter: \(.*\)\]/\1/p'); \
	[ "$$interp" = "$(TCC_ELFINTERP)" ] || { \
		echo "error: tcc interpreter is '$$interp', expected $(TCC_ELFINTERP)" >&2; exit 1; }; \
	! readelf -d rootfs/bin/tcc | grep -q 'libc\.so\.6\|ld-linux' || { \
		echo "error: tcc is linked against glibc" >&2; exit 1; }; \
	readelf -d rootfs/bin/tcc | grep -q '\[libc\.so\]' || { \
		echo "error: tcc missing NEEDED libc.so (musl)" >&2; exit 1; }; \
	chroot $(CURDIR)/rootfs /bin/tcc -vv 2>&1 | grep -q '$(TCC_ELFINTERP)' || { \
		echo "error: tcc -vv does not report elfinterp $(TCC_ELFINTERP)" >&2; exit 1; }; \
	chroot $(CURDIR)/rootfs /bin/tcc -vv 2>&1 | grep -q '/lib/tcc/libtcc1.a' || { \
		echo "error: tcc -vv does not search /lib/tcc/libtcc1.a" >&2; exit 1; }; \
	echo "tcc ok: interp=$$interp dynamic musl"

rootfs/bin/cc: rootfs/bin/tcc
	ln -sfn tcc $@

rootfs/bin/ar: rootfs/bin/tcc
	printf '%s\n' '#!/bin/sh' 'tcc -ar "$$@"' > $@
	chmod +x $@

rootfs/bin/ranlib: rootfs/bin/tcc
	printf '%s\n' '#!/bin/sh' 'exec true' > $@
	chmod +x $@

# --- kernel: one recipe family per PLATFORM (single writer for version.h) ---

LIN0_LINUX_PATCHES := $(sort $(wildcard patches/linux-radxacm5io-*.patch))

build/linux-src/Makefile:
	mkdir -p build
	git clone --depth=1 https://github.com/torvalds/linux.git build/linux-src

# Apply lin0 DTS/driver patches once per source tree checkout.
build/linux-src/.lin0-patched: build/linux-src/Makefile $(LIN0_LINUX_PATCHES)
	for p in $(LIN0_LINUX_PATCHES); do \
		patch -d build/linux-src -p1 -N < "$$p" || \
		patch -d build/linux-src -p1 -R -s --dry-run < "$$p"; \
	done
	grep -q 'hym8563: rtc@51' \
		build/linux-src/arch/arm64/boot/dts/rockchip/rk3588s-radxa-cm5-io.dts
	touch $@

configs/radxacm5io-linux.config: configs/radxacm5io-kernel.fragment build/linux-src/.lin0-patched
	sh scripts/gen-radxacm5io-linux-config.sh build/linux-src

ifeq ($(PLATFORM),radxacm5io)
rootfs/boot/Image rootfs/boot/$(RADXA_DTB) $(LINUX_HEADERS): configs/radxacm5io-linux.config \
		rootfs/bin/musl-gcc build/linux-src/.lin0-patched
	@echo "==> linux (radxacm5io)"
	mkdir -p build/dtbs rootfs/boot
	cp -f $(CURDIR)/configs/radxacm5io-linux.config build/linux-src/.config
	$(MAKE) -C build/linux-src ARCH=arm64 olddefconfig
	$(MAKE) -C build/linux-src ARCH=arm64 -j$$(nproc) Image modules dtbs
	$(MAKE) -C build/linux-src ARCH=arm64 \
		INSTALL_MOD_PATH=$(CURDIR)/rootfs \
		INSTALL_HDR_PATH=$(CURDIR)/rootfs \
		modules_install headers_install
	cp -f build/linux-src/arch/arm64/boot/Image rootfs/boot/Image
	cp -f build/linux-src/arch/arm64/boot/dts/rockchip/$(RADXA_DTB) \
		rootfs/boot/$(RADXA_DTB)
	cp -f rootfs/boot/$(RADXA_DTB) build/dtbs/
	strings rootfs/boot/$(RADXA_DTB) | grep -q haoyu,hym8563

else ifeq ($(PLATFORM),rpizero)
rootfs/boot/kernel.img $(LINUX_HEADERS): configs/rpizero-linux.config \
		rootfs/bin/musl-gcc build/linux-$(LINUXVER)/Makefile
	@echo "==> linux (rpizero)"
	mkdir -p rootfs/boot
	cp -f configs/rpizero-linux.config build/linux-$(LINUXVER)/.config
	$(MAKE) -C build/linux-$(LINUXVER) ARCH=arm CC=$(PLAT_CC) olddefconfig
	$(MAKE) -C build/linux-$(LINUXVER) ARCH=arm CC=$(PLAT_CC) \
		INSTALL_HDR_PATH=$(CURDIR)/rootfs \
		INSTALL_PATH=$(CURDIR)/rootfs/boot \
		INSTALL_MOD_PATH=$(CURDIR)/rootfs \
		zImage dtbs modules headers_install modules_install
	cp -f build/linux-$(LINUXVER)/arch/arm/boot/zImage rootfs/boot/kernel.img
	-cp -f build/linux-$(LINUXVER)/arch/arm/boot/dts/broadcom/bcm2835-rpi-zero*.dtb rootfs/boot/
	-cp -f build/linux-$(LINUXVER)/arch/arm/boot/dts/bcm2835-rpi-zero*.dtb rootfs/boot/

else ifeq ($(PLATFORM),x86_64)
$(LINUX_HEADERS): configs/x86_64-linux.config build/linux-$(LINUXVER)/Makefile
	@echo "==> linux headers (x86_64)"
	cp -f configs/x86_64-linux.config build/linux-$(LINUXVER)/.config
	$(MAKE) -C build/linux-$(LINUXVER) ARCH=x86_64 olddefconfig
	$(MAKE) -C build/linux-$(LINUXVER) ARCH=x86_64 \
		INSTALL_HDR_PATH=$(CURDIR)/rootfs headers_install

else ifeq ($(PLATFORM),x86_64-generic)
# Common PC/VM kernel: builtin storage/HID/console (no initrd). Cross-compile
# when the host is not x86_64 so macOS/arm64 builders can use a native gcc.
GENERIC_KMAKE := ARCH=x86_64
ifneq ($(HOST_ARCH),x86_64)
GENERIC_KMAKE += CROSS_COMPILE=x86_64-linux-gnu-
endif
rootfs/boot/vmlinuz $(LINUX_HEADERS): configs/x86_64-generic-linux.config \
		build/linux-$(GENERIC_LINUXVER)/Makefile
	@echo "==> linux (x86_64-generic $(GENERIC_LINUXVER))"
	mkdir -p rootfs/boot
	cp -f configs/x86_64-generic-linux.config build/linux-$(GENERIC_LINUXVER)/.config
	$(MAKE) -C build/linux-$(GENERIC_LINUXVER) $(GENERIC_KMAKE) olddefconfig
	$(MAKE) -C build/linux-$(GENERIC_LINUXVER) $(GENERIC_KMAKE) -j$$(nproc) bzImage modules
	$(MAKE) -C build/linux-$(GENERIC_LINUXVER) $(GENERIC_KMAKE) \
		INSTALL_HDR_PATH=$(CURDIR)/rootfs \
		INSTALL_PATH=$(CURDIR)/rootfs/boot \
		INSTALL_MOD_PATH=$(CURDIR)/rootfs \
		install headers_install modules_install
	# install(1) writes vmlinuz-<ver>; ship one copy as /boot/vmlinuz.
	# The EFI stub is the same bzImage — copy it onto the ESP at install time.
	cp -f rootfs/boot/vmlinuz-$(GENERIC_LINUXVER) rootfs/boot/vmlinuz
	rm -f rootfs/boot/System.map-$(GENERIC_LINUXVER) rootfs/boot/config-$(GENERIC_LINUXVER) \
		rootfs/boot/vmlinuz-$(GENERIC_LINUXVER) rootfs/boot/vmlinuz-$(GENERIC_LINUXVER).old \
		rootfs/boot/vmlinuz.old
	rm -rf rootfs/boot/efi

else
rootfs/boot/vmlinuz $(LINUX_HEADERS): configs/$(PLATFORM)-linux.config \
		rootfs/bin/musl-gcc build/linux-$(LINUXVER)/Makefile
	@echo "==> linux ($(PLATFORM))"
	cp -f configs/$(PLATFORM)-linux.config build/linux-$(LINUXVER)/.config
	$(MAKE) -C build/linux-$(LINUXVER) CC=$(PLAT_CC) olddefconfig
	$(MAKE) -C build/linux-$(LINUXVER) CC=$(PLAT_CC) \
		INSTALL_HDR_PATH=$(CURDIR)/rootfs \
		INSTALL_PATH=$(CURDIR)/rootfs/boot \
		INSTALL_MOD_PATH=$(CURDIR)/rootfs \
		install headers_install modules_install
endif

# --- skeleton / post-install ------------------------------------------------

.PHONY: skeleton
skeleton: rootfs/bin/init rootfs/bin/hotplugd $(INIT_DEPS)

.PHONY: skeleton-chroot
skeleton-chroot: skeleton build/tinycc/.git scripts/make-target.sh
	@echo "==> chroot tcc pass3"
	cp scripts/make-target.sh rootfs/tmp/make-target.sh
	rm -rf rootfs/tmp/tinycc && cp -a build/tinycc rootfs/tmp/tinycc
	sudo mount -v --bind /dev rootfs/dev
	sudo mount -vt devpts devpts -o gid=5,mode=0620 rootfs/dev/pts
	sudo mount -vt proc proc rootfs/proc
	sudo mount -vt sysfs sysfs rootfs/sys
	sudo chroot rootfs /bin/env -i HOME=/home/root PATH=/bin \
		/tmp/make-target.sh \
		|| { sudo scripts/umounts.sh; exit 1; }
	sudo scripts/umounts.sh

# Host-only bits left after packaging the rootfs.
define finish_rootfs
	rm -f rootfs/bin/musl-gcc rootfs/lib/musl-gcc.specs \
		rootfs/lib/ld-linux-$(MUSL_ARCH).so.1
	rm -rf rootfs/tmp
	mkdir -p rootfs/tmp
	chmod 1777 rootfs/tmp
	$(if $(filter x86_64,$(PLATFORM)),rm -rf rootfs/home/root && mkdir -p rootfs/home/root)
	-command -v sudo >/dev/null && sudo scripts/umounts.sh >/dev/null || true
endef

define POST_INSTALL_RULE
.PHONY: post-install-$(1)
post-install-$(1): skeleton-chroot
	@echo "==> post-install ($(1))"
	$(if $(wildcard scripts/post-install-$(1).sh),cd build && export outdir=$(CURDIR)/rootfs PLATFORM=$(1) linuxver=$(LINUXVER) linux_src=$(CURDIR)/build/linux-$(LINUXVER) && . $(CURDIR)/scripts/post-install-$(1).sh)
	$(finish_rootfs)
endef
$(foreach p,$(filter-out radxacm5io sanders,$(PLATFORMS)),$(eval $(call POST_INSTALL_RULE,$(p))))

# --- platform tarballs ------------------------------------------------------

RADXA_BUILDER_PKGS := build-essential gcc g++ make bison flex bc kmod cpio rsync \
	gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu \
	libncurses-dev libelf-dev dwarves \
	git curl ca-certificates xz-utils bzip2 \
	python3 python3-dev python3-setuptools python3-pyelftools \
	device-tree-compiler u-boot-tools swig libgnutls28-dev \
	dosfstools e2fsprogs fdisk util-linux parted gdisk musl-tools xxd

define PLAT_RULE
.PHONY: $(1)
$(1): rootfs-$(1).tar.gz

rootfs-$(1).tar.gz: force-platform-$(1) configs/$(1)-linux.config configs/$(1)-toybox.config \
		rootfs/bin/init $(ROOTFS_ETC)
	@echo "==> tar rootfs-$(1).tar.gz"
	rm -rf rootfs/tmp
	mkdir -p rootfs/tmp
	chmod 1777 rootfs/tmp
	$(if $(filter x86_64,$(1)),rm -rf rootfs/home/root && mkdir -p rootfs/home/root)
	cd rootfs && tar czf $(CURDIR)/rootfs-$(1).tar.gz .
	@echo "Build complete: rootfs-$(1).tar.gz"

.PHONY: force-platform-$(1)
force-platform-$(1):
	@$(MAKE) PLATFORM=$(1) post-install-$(1)
endef
$(foreach p,$(filter-out radxacm5io x86_64-generic sanders,$(PLATFORMS)),$(eval $(call PLAT_RULE,$(p))))

# --- x86_64-generic (userland + kernel for PCs and VMs) ---------------------
#
# Linux x86_64: native `make x86_64-generic`.
# macOS / other: kernel is cross-built in an arm64 container (case-sensitive
# volume for the kernel tree); userland is reused from rootfs-x86_64.tar.gz
# or rebuilt in linux/amd64.

GENERIC_BUILDER := lin0-x86_64-generic-builder:latest
GENERIC_KVOL    := lin0-linux-$(GENERIC_LINUXVER)
GENERIC_TAR     := rootfs-x86_64-generic.tar.gz

.PHONY: x86_64-generic force-platform-x86_64-generic generic-builder generic-via-docker generic-assemble

force-platform-x86_64-generic:
	@$(MAKE) PLATFORM=x86_64-generic post-install-x86_64-generic

$(GENERIC_TAR): force-platform-x86_64-generic configs/x86_64-generic-linux.config \
		configs/x86_64-generic-toybox.config rootfs/bin/init $(ROOTFS_ETC)
	@echo "==> tar $(GENERIC_TAR)"
	rm -rf rootfs/tmp
	mkdir -p rootfs/tmp
	chmod 1777 rootfs/tmp
	cd rootfs && tar czf $(CURDIR)/$(GENERIC_TAR) .
	@echo "Build complete: $(GENERIC_TAR)"

ifeq ($(HOST_OS),Linux)
x86_64-generic: $(GENERIC_TAR)
else
x86_64-generic:
	$(MAKE) generic-via-docker
endif

generic-builder:
	@printf '%s\n' \
		'FROM debian:bookworm-slim' \
		'ENV DEBIAN_FRONTEND=noninteractive' \
		'RUN apt-get update && apt-get install -y --no-install-recommends \' \
		' build-essential make bison flex bc python3 rsync kmod \' \
		' gcc-x86-64-linux-gnu binutils-x86-64-linux-gnu \' \
		' libelf-dev libssl-dev ca-certificates xz-utils \' \
		' && rm -rf /var/lib/apt/lists/*' \
		'WORKDIR /src' \
	| docker build --platform linux/arm64 -t "$(GENERIC_BUILDER)" -

generic-via-docker: generic-builder
	@echo "==> x86_64-generic via docker (kernel cross + assemble)"
	docker volume create $(GENERIC_KVOL) >/dev/null
	docker run --rm --platform linux/arm64 \
		-v "$(CURDIR):/src" \
		-v "$(GENERIC_KVOL):/src/build/linux-$(GENERIC_LINUXVER)" \
		"$(GENERIC_BUILDER)" \
		make PLATFORM=x86_64-generic HOST_ARCH=aarch64 rootfs/boot/vmlinuz
	$(MAKE) generic-assemble

# Wrap the published x86_64 userland with the newly built kernel + modules.
generic-assemble:
	@echo "==> assemble $(GENERIC_TAR)"
	@test -f rootfs/boot/vmlinuz || { echo "missing rootfs/boot/vmlinuz" >&2; exit 1; }
	@TAR=; \
	if [ -f www/rootfs-x86_64.tar.gz ]; then TAR=www/rootfs-x86_64.tar.gz; \
	elif [ -f rootfs-x86_64.tar.gz ]; then TAR=rootfs-x86_64.tar.gz; fi; \
	if [ -n "$$TAR" ]; then \
		tmp=$$(mktemp -d); \
		tar xzf "$$TAR" -C "$$tmp"; \
		mkdir -p "$$tmp/boot" "$$tmp/lib"; \
		cp -f rootfs/boot/vmlinuz "$$tmp/boot/vmlinuz"; \
		if [ -d rootfs/lib/modules ]; then \
			rm -rf "$$tmp/lib/modules"; \
			cp -a rootfs/lib/modules "$$tmp/lib/"; \
			rm -f "$$tmp"/lib/modules/*/build "$$tmp"/lib/modules/*/source; \
		fi; \
		cp -f init "$$tmp/bin/init" && chmod +x "$$tmp/bin/init"; \
		rm -rf "$$tmp/tmp" && mkdir -p "$$tmp/tmp" "$$tmp/home/root"; \
		chmod 1777 "$$tmp/tmp"; \
		tar czf $(GENERIC_TAR) -C "$$tmp" .; \
		rm -rf "$$tmp"; \
	else \
		$(MAKE) PLATFORM=x86_64-generic $(GENERIC_TAR); \
	fi
	@ls -lh $(GENERIC_TAR)

# --- radxa boot files + image -----------------------------------------------

RTL_FW_SRC := $(wildcard linux-firmware/rtlwifi/rtl8188eufw.bin)
RTL_FW_DST := $(patsubst linux-firmware/%,rootfs/lib/firmware/%,$(RTL_FW_SRC))

ifneq ($(RTL_FW_SRC),)
rootfs/lib/firmware/rtlwifi/rtl8188eufw.bin: linux-firmware/rtlwifi/rtl8188eufw.bin
	mkdir -p $(dir $@)
	cp -f $< $@
endif

rootfs/boot/extlinux/extlinux.conf: rootfs/boot/Image $(RTL_FW_DST)
	mkdir -p $(dir $@) rootfs/lib/firmware/rtlwifi rootfs/bin
	printf '%s\n' \
		'DEFAULT lin0' 'TIMEOUT 10' 'MENU TITLE lin0 CM5 IO' \
		'LABEL lin0' '	MENU LABEL lin0 root=LABEL=$(RADXA_ROOT_LABEL)' \
		'	LINUX /boot/Image' '	FDT /boot/$(RADXA_DTB)' \
		'	APPEND $(RADXA_CMN) root=LABEL=$(RADXA_ROOT_LABEL) rootfstype=ext4' \
		'LABEL lin0-mmc0' '	MENU LABEL lin0 root=/dev/mmcblk0p3' \
		'	LINUX /boot/Image' '	FDT /boot/$(RADXA_DTB)' \
		'	APPEND $(RADXA_CMN) root=/dev/mmcblk0p3 rootfstype=ext4' \
		> $@

rootfs/boot/fat-extlinux/extlinux.conf: rootfs/boot/Image
	mkdir -p $(dir $@)
	printf '%s\n' \
		'DEFAULT lin0' 'TIMEOUT 10' 'MENU TITLE lin0 CM5 IO FAT' \
		'LABEL lin0' '	MENU LABEL lin0' \
		'	LINUX /Image' '	FDT /$(RADXA_DTB)' \
		'	APPEND $(RADXA_CMN) root=LABEL=$(RADXA_ROOT_LABEL) rootfstype=ext4' \
		> $@

rootfs/boot/lin0.id:
	mkdir -p $(dir $@)
	printf 'lin0 radxa-cm5-io\n' > $@

.PHONY: radxacm5io-bootfiles
radxacm5io-bootfiles: rootfs/boot/extlinux/extlinux.conf \
	rootfs/boot/fat-extlinux/extlinux.conf rootfs/boot/lin0.id \
	rootfs/lib/firmware/regulatory.db $(RTL_FW_DST)

.PHONY: post-install-radxacm5io
post-install-radxacm5io: skeleton radxacm5io-bootfiles \
		$(LINUX_HEADERS) rootfs/bin/toybox rootfs/bin/tcc \
		$(ROOTFS_TLS_LIBS) $(ROOTFS_TLS_HDRS)
	@echo "==> post-install (radxacm5io)"
	@test -f rootfs/include/tls.h
	@ls -lh rootfs/bin/toybox rootfs/bin/tcc rootfs/bin/hotplugd \
		rootfs/include/tls.h $(ROOTFS_TLS_LIBS)
	$(finish_rootfs)

# Build the arm64 toolchain image from an inline Dockerfile (Docker layer-caches repeats).
.PHONY: radxacm5io-builder
radxacm5io-builder:
	docker info >/dev/null
	@echo "==> $(RADXA_BUILDER)"
	@printf '%s\n' \
		'FROM debian:bookworm-slim' \
		'ENV DEBIAN_FRONTEND=noninteractive' \
		'RUN apt-get update && apt-get install -y --no-install-recommends \' \
		' $(RADXA_BUILDER_PKGS) \' \
		' && rm -rf /var/lib/apt/lists/*' \
		'WORKDIR /work' \
	| docker build --platform linux/arm64 -t "$(RADXA_BUILDER)" -

# On macOS/host != Linux, build the whole rootfs inside the aarch64 builder image.
.PHONY: radxacm5io-rootfs
ifneq ($(HOST_OS),Linux)
radxacm5io-rootfs: radxacm5io-builder
	docker run --rm --platform linux/arm64 \
		-e RADXA_LINUXVER="$(RADXA_LINUXVER)" \
		-v "$(CURDIR):/work" -w /work \
		"$(RADXA_BUILDER)" \
		make PLATFORM=radxacm5io RADXA_LINUXVER="$(RADXA_LINUXVER)" post-install-radxacm5io
else
radxacm5io-rootfs:
	@$(MAKE) PLATFORM=radxacm5io post-install-radxacm5io
endif

# Privileged p3 format/mount/rsync — piped into `docker run ... bash -s` (no script file).
RADXA_P3_PKGS := util-linux e2fsprogs rsync

.PHONY: radxacm5io-img
radxacm5io-img: $(RADXA_OFFICIAL) radxacm5io-rootfs
	@echo "==> hybrid image lin0-radxacm5io.img (p3=$(RADXA_P3_MB)MiB)"
	@P3_SECTS=$$(($(RADXA_P3_MB)*1024*1024/512)); \
	HEAD_BYTES=$$(($(RADXA_P3_LBA)*512)); \
	TOTAL_BYTES=$$((($(RADXA_P3_LBA)+P3_SECTS)*512)); \
	rm -f lin0-radxacm5io.img; \
	dd if="$(RADXA_OFFICIAL)" of=lin0-radxacm5io.img bs=4M \
		count=$$(((HEAD_BYTES+4194303)/4194304)) status=none; \
	python3 -c "p='lin0-radxacm5io.img';h=$$HEAD_BYTES;t=$$TOTAL_BYTES;f=open(p,'r+b');f.truncate(h);f.truncate(t);f.close();print('image bytes',t)"; \
	python3 scripts/gpt-resize-p3.py lin0-radxacm5io.img $(RADXA_P3_LBA) $$P3_SECTS; \
	printf '%s\n' \
		'set -euo pipefail' \
		'export DEBIAN_FRONTEND=noninteractive' \
		'apt-get update -qq && apt-get install -y -qq $(RADXA_P3_PKGS) >/dev/null' \
		'IMG=/work/lin0-radxacm5io.img' \
		'ROOTFS=/work/rootfs' \
		'MNT=/mnt/p3' \
		'mkdir -p "$$MNT"' \
		'OFF=$$((P3_START_LBA*512))' \
		'SZ=$$((P3_SECTS*512))' \
		'LOOP=$$(losetup --find --show -o "$$OFF" --sizelimit "$$SZ" "$$IMG")' \
		'LOOP_SZ=$$(blockdev --getsize64 "$$LOOP")' \
		'echo "p3 loop $$LOOP_SZ bytes (want $$SZ)"' \
		'test "$$LOOP_SZ" -eq "$$SZ"' \
		'mkfs.ext4 -F -b 4096 -L "$$ROOT_LABEL" -U "$$ROOT_UUID" "$$LOOP"' \
		'mount "$$LOOP" "$$MNT"' \
		'rsync -aH "$$ROOTFS"/ "$$MNT"/' \
		'chmod 755 "$$MNT/lib/libc.so"' \
		'ln -sfn libc.so "$$MNT/lib/ld-musl-aarch64.so.1"' \
		'rm -f "$$MNT/lib/ld-linux-"* "$$MNT/lib/ld-linux.so.2"' \
		'mkdir -p "$$MNT/bin" "$$MNT/boot/extlinux" "$$MNT/proc" "$$MNT/sys" "$$MNT/dev" "$$MNT/tmp" "$$MNT/run"' \
		'chmod 1777 "$$MNT/tmp"' \
		'install -m 0755 /work/init /work/hotplugd "$$MNT/bin/"' \
		'test -f "$$MNT/include/tls.h" && test -f "$$MNT/bin/hotplugd"' \
		'sync' \
		'umount "$$MNT"' \
		'losetup -d "$$LOOP"' \
		'echo p3 done' \
	| docker run --rm -i --privileged \
		-e P3_START_LBA="$(RADXA_P3_LBA)" -e P3_SECTS="$$P3_SECTS" \
		-e ROOT_UUID="$(RADXA_ROOT_UUID)" -e ROOT_LABEL="$(RADXA_ROOT_LABEL)" \
		-v "$(CURDIR):/work" debian:bookworm-slim \
		bash -s
	@ls -lh lin0-radxacm5io.img

.PHONY: radxacm5io
radxacm5io: radxacm5io-img
	@echo "==> tar rootfs-radxacm5io.tar.gz"
	cd rootfs && tar czf $(CURDIR)/rootfs-radxacm5io.tar.gz .
	@ls -lh lin0-radxacm5io.img rootfs-radxacm5io.tar.gz
	@echo "Flash: rkdeveloptool wl 0 lin0-radxacm5io.img"

# --- extra packages (libnl, wpa_supplicant), one target per platform --------

LIBNLVER := 3.11.0
WPAVER   := 2.11
LIBNLURL := https://github.com/thom311/libnl/releases/download/libnl3_11_0/libnl-$(LIBNLVER).tar.gz
WPAURL   := https://w1.fi/releases/wpa_supplicant-$(WPAVER).tar.gz

# rpizero is arm. The three PC targets are x86_64. Every other board is aarch64.
pkgs_arch = $(if $(filter rpizero,$(1)),arm,$(if $(filter x86_64 x86_64-generic hpelitedesk,$(1)),x86_64,aarch64))

build/libnl-$(LIBNLVER).tar.gz:
	mkdir -p build
	curl -fL --retry 3 -o $@ "$(LIBNLURL)"

build/libnl-$(LIBNLVER)/configure: build/libnl-$(LIBNLVER).tar.gz
	tar xf $< -C build

build/wpa_supplicant-$(WPAVER).tar.gz:
	mkdir -p build
	curl -fL --retry 3 -o $@ "$(WPAURL)"

build/wpa_supplicant-$(WPAVER)/wpa_supplicant/Makefile: build/wpa_supplicant-$(WPAVER).tar.gz
	tar xf $< -C build

# Musl cross compilers; PKGS_CC overrides. x86_64 prefers the musl-gcc
# wrapper in rootfs/ when that exists.
pkgs_cc_aarch64 = $(or $(PKGS_CC),aarch64-linux-musl-gcc)
pkgs_cc_arm     = $(or $(PKGS_CC),arm-linux-musleabi-gcc)
pkgs_cc_x86_64  = $(or $(PKGS_CC),$(if $(wildcard rootfs/bin/musl-gcc),$(CURDIR)/rootfs/bin/musl-gcc,x86_64-linux-musl-gcc))
PKGS_JOBS := $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
# lin0's dynamic linker is /lib/libc.so, not ld-musl-*.so.1.
PKGS_LDFLAGS := -Wl,-rpath,/lib -Wl,-dynamic-linker,/lib/libc.so
# libnl's ematch parser needs bison >= 3; macOS ships 2.3. Use Homebrew's.
PKGS_BISON := $(firstword $(patsubst %/bison,%,$(wildcard /opt/homebrew/opt/bison/bin/bison /usr/local/opt/bison/bin/bison)))
PKGS_PATH := $(if $(PKGS_BISON),PATH="$(PKGS_BISON):$$$$PATH")
# The sub-builds are other projects: do not hand them our make flags.
PKGS_MAKE := MAKEFLAGS= make -j$(PKGS_JOBS)

# One libnl + wpa_supplicant build per arch, installed under build/pkgs/ARCH.
# The source trees are shared, so each build starts from a clean tree.
define PKGS_ARCH_RULE
build/pkgs/$(1)/lib/libnl-3.so: build/libnl-$(LIBNLVER)/configure
	@command -v "$(pkgs_cc_$(1))" >/dev/null 2>&1 || [ -x "$(pkgs_cc_$(1))" ] || \
		{ echo "error: need a $(1) musl compiler ($(pkgs_cc_$(1)))" >&2; exit 1; }
	cd build/libnl-$(LIBNLVER) && { $(PKGS_MAKE) distclean >/dev/null 2>&1 || true; } && \
		$(PKGS_PATH) ./configure --prefix=$(CURDIR)/build/pkgs/$(1) --host=$(1)-linux \
			CC="$(pkgs_cc_$(1))" CFLAGS=-Os LDFLAGS="$(PKGS_LDFLAGS)" \
			--disable-static --enable-shared --disable-cli --disable-dependency-tracking && \
		$(PKGS_PATH) $(PKGS_MAKE) && $(PKGS_MAKE) install

# CFLAGS and LDFLAGS go in the environment so wpa_supplicant's += lines
# keep their own -I paths.
build/pkgs/$(1)/bin/wpa_supplicant: build/pkgs/$(1)/lib/libnl-3.so \
		build/wpa_supplicant-$(WPAVER)/wpa_supplicant/Makefile configs/wpa_supplicant.config
	cp configs/wpa_supplicant.config build/wpa_supplicant-$(WPAVER)/wpa_supplicant/.config
	cd build/wpa_supplicant-$(WPAVER)/wpa_supplicant && { $(PKGS_MAKE) clean >/dev/null 2>&1 || true; } && \
		PKG_CONFIG_PATH=$(CURDIR)/build/pkgs/$(1)/lib/pkgconfig \
		CFLAGS="-Os -I$(CURDIR)/build/pkgs/$(1)/include" \
		LDFLAGS="-L$(CURDIR)/build/pkgs/$(1)/lib $(PKGS_LDFLAGS)" \
		$(PKGS_MAKE) CC="$(pkgs_cc_$(1))" wpa_supplicant wpa_cli
	mkdir -p build/pkgs/$(1)/bin
	install -m 0755 build/wpa_supplicant-$(WPAVER)/wpa_supplicant/wpa_supplicant \
		build/wpa_supplicant-$(WPAVER)/wpa_supplicant/wpa_cli build/pkgs/$(1)/bin/
endef
$(foreach a,aarch64 arm x86_64,$(eval $(call PKGS_ARCH_RULE,$(a))))

define PKGS_RULE
.PHONY: $(1)-pkgs
$(1)-pkgs: build/pkgs/$(call pkgs_arch,$(1))/bin/wpa_supplicant \
		etc/wpa_supplicant.conf.example
	mkdir -p rootfs/bin rootfs/lib rootfs/etc
	install -m 0755 build/pkgs/$(call pkgs_arch,$(1))/bin/wpa_supplicant rootfs/bin/wpa_supplicant
	install -m 0755 build/pkgs/$(call pkgs_arch,$(1))/bin/wpa_cli rootfs/bin/wpa_cli
	cp -a build/pkgs/$(call pkgs_arch,$(1))/lib/libnl-3.so* rootfs/lib/
	cp -a build/pkgs/$(call pkgs_arch,$(1))/lib/libnl-genl-3.so* rootfs/lib/
	install -m 0644 etc/wpa_supplicant.conf.example rootfs/etc/wpa_supplicant.conf.example
	@echo "installed wpa_supplicant for $(1) ($(call pkgs_arch,$(1))) into rootfs/"
endef
$(foreach p,$(PLATFORMS),$(eval $(call PKGS_RULE,$(p))))

# --- sanders (Moto G5s Plus): kernel, modules, cache image, root image ------
# Kernel config is configs/sanders-linux.config. Flash commands are in the README.

.PHONY: sanders sanders-kernel sanders-modules sanders-cache sanders-root

build/sanders/.patched: $(SANDERS_PATCHES)
	@test -d "$(SANDERS_LINUX_SRC)" || { \
		echo "error: kernel tree not found: $(SANDERS_LINUX_SRC)" >&2; exit 1; }
	@if [ ! -f "$(SANDERS_LINUX_SRC)/arch/arm64/boot/dts/qcom/$(SANDERS_DTB_NAME:.dtb=.dts)" ]; then \
		test -n "$(SANDERS_PATCHES)" || { \
			echo "error: no patches/linux-sanders-*.patch" >&2; exit 1; }; \
		for p in $(SANDERS_PATCHES); do \
			echo "==> patch $$p"; \
			patch -d "$(SANDERS_LINUX_SRC)" -p1 < "$$p"; \
		done; \
	fi
	@test -f "$(SANDERS_LINUX_SRC)/arch/arm64/boot/dts/qcom/$(SANDERS_DTB_NAME:.dtb=.dts)"
	mkdir -p $(dir $@)
	touch $@

build/sanders/.kernel: configs/sanders-linux.config build/sanders/.patched
	@echo "==> linux (sanders) $(SANDERS_LINUX_SRC)"
	$(MAKE) -C "$(SANDERS_LINUX_SRC)" ARCH=arm64 CROSS_COMPILE="$(SANDERS_CROSS)" defconfig
	# -O: merge_config.sh writes to the current directory otherwise.
	"$(SANDERS_LINUX_SRC)/scripts/kconfig/merge_config.sh" -m -O "$(SANDERS_LINUX_SRC)" \
		"$(SANDERS_LINUX_SRC)/.config" $(CURDIR)/configs/sanders-linux.config
	$(MAKE) -C "$(SANDERS_LINUX_SRC)" ARCH=arm64 CROSS_COMPILE="$(SANDERS_CROSS)" olddefconfig
	@for c in CONFIG_QRTR=y CONFIG_QCOM_SYSMON=y CONFIG_QCOM_MDT_LOADER=y \
		CONFIG_QCOM_IPA2_LITE=m CONFIG_RMNET=m \
		CONFIG_SND_SOC_APQ8016_SBC=m CONFIG_SND_SOC_QDSP6=m \
		CONFIG_QCOM_Q6V5_PAS=m CONFIG_SND_SOC_MSM8916_WCD_ANALOG=m \
		CONFIG_SND_SOC_MSM8916_WCD_DIGITAL=m CONFIG_SND_SOC_QDSP6_Q6VOICE=m; do \
		grep -qx "$$c" "$(SANDERS_LINUX_SRC)/.config" || { \
			echo "error: $$c not in the merged kernel config" >&2; exit 1; }; \
	done
	$(MAKE) -C "$(SANDERS_LINUX_SRC)" ARCH=arm64 CROSS_COMPILE="$(SANDERS_CROSS)" \
		-j$$(nproc 2>/dev/null || echo 4) \
		Image.gz qcom/$(SANDERS_DTB_NAME) $(SANDERS_KOS)
	mkdir -p $(dir $@)
	touch $@

sanders-kernel: build/sanders/.kernel

# Stage $(SANDERS_KOS) and write modules.dep. Release string is the
# built kernel's, unless SANDERS_IMAGE is set.
build/sanders/release: build/sanders/.kernel
	@command -v depmod >/dev/null || { echo "error: need depmod" >&2; exit 1; }
	@set -e; \
	rel=$$(cat "$(SANDERS_LINUX_SRC)/include/config/kernel.release"); \
	src="$(SANDERS_LINUX_SRC)"; \
	base=build/sanders/depmod/lib/modules/$$rel; \
	rm -rf build/sanders/depmod build/sanders/modules; \
	for ko in $(SANDERS_KOS); do \
		mkdir -p $$base/kernel/$$(dirname $$ko); \
		cp $$src/$$ko $$base/kernel/$$ko; \
	done; \
	cp $$src/modules.order $$src/modules.builtin $$src/modules.builtin.modinfo $$base/ 2>/dev/null || true; \
	depmod -b build/sanders/depmod $$rel; \
	mkdir -p build/sanders/modules; \
	cp -a $$base build/sanders/modules/$$rel; \
	printf '%s\n' $$rel > $@

sanders-modules: build/sanders/release

DEBUGFS := $(or $(shell command -v debugfs 2>/dev/null),$(wildcard /opt/homebrew/opt/e2fsprogs/sbin/debugfs),debugfs)

# mke2fs -d copies the build user's uid/gid into the image (501 on a Mac),
# so the phone saw those files as some other account. Make every file
# root's. $(1) image, $(2) staging dir.
define e2fs_root_owned
( cd $(2) && find . -mindepth 1 ) | while IFS= read -r p; do \
	printf 'sif "%s" uid 0\nsif "%s" gid 0\n' "$${p#.}" "$${p#.}"; \
done > $(2).debugfs; \
printf 'sif / uid 0\nsif / gid 0\n' >> $(2).debugfs; \
"$(DEBUGFS)" -w -f $(2).debugfs $(1) >/dev/null 2>&1; \
rm -f $(2).debugfs
endef

ifeq ($(SANDERS_IMAGE),)
lin0-sanders-cache.img: build/sanders/release
	@command -v mke2fs >/dev/null || { echo "error: need mke2fs" >&2; exit 1; }
	@set -e; \
	rel=$$(cat build/sanders/release); \
	image="$(SANDERS_LINUX_SRC)/arch/arm64/boot/Image.gz"; \
	dtb="$(SANDERS_LINUX_SRC)/arch/arm64/boot/dts/qcom/$(SANDERS_DTB_NAME)"; \
	mods=build/sanders/modules/$$rel; \
	stage=build/sanders/cache; \
	rm -rf $$stage; \
	mkdir -p $$stage/extlinux $$stage/boot/extlinux $$stage/modules; \
	cp -a $$mods $$stage/modules/$$rel; \
	cp $$image $$stage/Image.gz; \
	cp $$image $$stage/boot/Image.gz; \
	cp $$dtb $$stage/$(SANDERS_DTB_NAME); \
	cp $$dtb $$stage/boot/$(SANDERS_DTB_NAME); \
	printf '%s\n' 'timeout 1' 'default lin0' '' 'label lin0' \
		'    linux /Image.gz' '    fdt /$(SANDERS_DTB_NAME)' \
		'    append $(SANDERS_CMDLINE)' > $$stage/extlinux/extlinux.conf; \
	cp $$stage/extlinux/extlinux.conf $$stage/boot/extlinux/extlinux.conf; \
	rm -f $@; \
	truncate -s 256M $@; \
	mke2fs -t ext2 -F -L boot -d $$stage $@ >/dev/null; \
	$(call e2fs_root_owned,$@,$$stage); \
	ls -lh $@; \
	echo "cache label boot, 256 MiB, kernel release $$rel"
else
lin0-sanders-cache.img: $(SANDERS_IMAGE) $(SANDERS_DTB) $(SANDERS_MODULES)/modules.dep
	@command -v mke2fs >/dev/null || { echo "error: need mke2fs" >&2; exit 1; }
	@set -e; \
	rel="$(SANDERS_RELEASE)"; \
	stage=build/sanders/cache; \
	rm -rf $$stage; \
	mkdir -p $$stage/extlinux $$stage/boot/extlinux $$stage/modules; \
	cp -a "$(SANDERS_MODULES)" $$stage/modules/$$rel; \
	cp "$(SANDERS_IMAGE)" $$stage/Image.gz; \
	cp "$(SANDERS_IMAGE)" $$stage/boot/Image.gz; \
	cp "$(SANDERS_DTB)" $$stage/$(SANDERS_DTB_NAME); \
	cp "$(SANDERS_DTB)" $$stage/boot/$(SANDERS_DTB_NAME); \
	printf '%s\n' 'timeout 1' 'default lin0' '' 'label lin0' \
		'    linux /Image.gz' '    fdt /$(SANDERS_DTB_NAME)' \
		'    append $(SANDERS_CMDLINE)' > $$stage/extlinux/extlinux.conf; \
	cp $$stage/extlinux/extlinux.conf $$stage/boot/extlinux/extlinux.conf; \
	rm -f $@; \
	truncate -s 256M $@; \
	mke2fs -t ext2 -F -L boot -d $$stage $@ >/dev/null; \
	$(call e2fs_root_owned,$@,$$stage); \
	ls -lh $@; \
	echo "cache label boot, 256 MiB, kernel release $$rel"
endif

SANDERS_SRCS := pkg/sanders/qmi-online.c pkg/sanders/qmi-wds6.c pkg/sanders/ifaddr.c \
	pkg/sanders/sntp.c pkg/sanders/portfwd.c pkg/sanders/qmi-sms.c \
	pkg/sanders/qmi-sms.h pkg/sanders/qmi-hook.h pkg/sanders/modem-addr.c \
	pkg/sanders/panel-log.h pkg/sanders/panel-klog.c \
	pkg/sanders/modem.example

lin0-sanders-root.img: $(SANDERS_ROOT_TAR) pkg/sanders/init \
		pkg/sanders/panel-status pkg/sanders/modem-start \
		pkg/sanders/ipa-session $(SANDERS_SRCS)
	@test -n "$(SANDERS_ROOT_TAR)" || { \
		echo "error: missing www/rootfs-arm64.tar.gz" >&2; exit 1; }
	@command -v mke2fs >/dev/null || { echo "error: need mke2fs" >&2; exit 1; }
	@set -e; \
	stage=build/sanders/root; \
	rm -rf $$stage; \
	mkdir -p $$stage; \
	tar xzf "$(SANDERS_ROOT_TAR)" -C $$stage --strip-components=1; \
	install -m 0755 pkg/sanders/init $$stage/bin/init; \
	install -m 0755 pkg/sanders/panel-status $$stage/bin/panel-status; \
	install -m 0755 pkg/sanders/modem-start $$stage/bin/modem-start; \
	install -m 0755 pkg/sanders/ipa-session $$stage/bin/ipa-session; \
	mkdir -p $$stage/src; \
	for c in $(SANDERS_SRCS); do install -m 0644 $$c $$stage/src/; done; \
	install -m 0644 pkg/sanders/modem.example $$stage/etc/modem.example; \
	rm -rf $$stage/tmp; \
	mkdir -p $$stage/tmp $$stage/proc $$stage/sys $$stage/dev $$stage/run $$stage/var/log; \
	chmod 1777 $$stage/tmp; \
	rm -f $@; \
	truncate -s 256M $@; \
	mke2fs -t ext4 -F -L lin0root -d $$stage $@ >/dev/null; \
	$(call e2fs_root_owned,$@,$$stage); \
	ls -lh $@; \
	echo "root label lin0root, 256 MiB, from $(SANDERS_ROOT_TAR)"

# Same shape as the other platforms' tarballs: the root image's tree,
# with the kernel, dtb and extlinux in /boot and the modules in
# /lib/modules (init copies them from the cache partition at boot).
rootfs-sanders.tar.gz: lin0-sanders-cache.img lin0-sanders-root.img
	@set -e; \
	t=build/sanders/tar; \
	rm -rf $$t; \
	mkdir -p $$t/boot $$t/lib/modules; \
	cp -a build/sanders/root/. $$t/; \
	rm -rf $$t/lost+found; \
	cp -a build/sanders/cache/Image.gz build/sanders/cache/$(SANDERS_DTB_NAME) \
		build/sanders/cache/extlinux $$t/boot/; \
	cp -a build/sanders/cache/modules/. $$t/lib/modules/; \
	tar czf $@ --owner=0 --group=0 --numeric-owner -C $$t .; \
	ls -lh $@

sanders-cache: lin0-sanders-cache.img
sanders-root: lin0-sanders-root.img
sanders: lin0-sanders-cache.img lin0-sanders-root.img rootfs-sanders.tar.gz

# --- meta -------------------------------------------------------------------

.PHONY: all help list clean distclean umount-rootfs mount-rootfs rpizero-img

rpizero-img: rootfs-rpizero.tar.gz
	scripts/mkimg-rpizero.sh

ifeq ($(filter $(PLATFORM),$(PLATFORMS)),)
all:
	@echo "Host arch is $(HOST_ARCH); pick an explicit platform:"
	@echo "  $(PLATFORMS)"
	@exit 1
else
all: $(PLATFORM)
endif

help:
	@echo "lin0 — each platform is a Make target."
	@echo "  make <platform>   one of: $(PLATFORMS)"
	@echo "  make x86_64-generic   userland + current PC/VM kernel (tarball)"
	@echo "  make radxacm5io   rootfs tarball + hybrid image"
	@echo "  make sanders      Moto G5s Plus cache image + root image"
	@echo "  make <platform>-pkgs   libnl + wpa_supplicant into that platform's rootfs"
	@echo "  make rootfs-home-pkg  copy pkg/* into rootfs/home/root"
	@echo "  make rpizero-img  SD image from rootfs-rpizero.tar.gz"
	@echo "  Edit etc/*, init, configs/* — then rebuild."

list:
	@echo "Platforms: $(PLATFORMS)"

umount-rootfs:
	-sudo scripts/umounts.sh >/dev/null

mount-rootfs:
	sudo scripts/mounts.sh

clean: umount-rootfs
	rm -rf rootfs
	rm -f rootfs-*.tar.gz rootfs-*.tar.xz lin0-*.img lin0-*.tar.gz lin0-*.tar.xz build/cacert.pem build/cacert.pem.tmp*

distclean: umount-rootfs
	rm -rf build rootfs
	rm -f rootfs-*.tar.gz rootfs-*.tar.xz lin0-*.img lin0-*.tar.gz lin0-*.tar.xz

.DEFAULT_GOAL := all
