#!/system/bin/sh
# Runs a command in the guest root filesystem under gdsup and proot, as the app user (run-as).
# Usage: gd-run.sh COMMAND [ARGS...] | gd-run.sh --boot   (V=1 for supervisor debug output)
# --boot starts the guest's init in its second stage, the way the installed version expects.
P=io.github.aaron_gh.guestdroid
L=${GD_LIB:-$(dirname "$(pm path $P 2>/dev/null | cut -d: -f2)")/lib/arm64}
[ -d "$L" ] || { echo "set GD_LIB to the app native library directory" >&2; exit 1; }
G=${GD_HOME:-/data/user/0/$P/files/gd}
R=${GD_ROOTFS:-$G/rootfs}
# Unix socket paths are limited to 107 bytes, which a version's rootfs path can exceed: the
# running guest's /dev/socket is also reached through this link.
mkdir -p "$R/dev/socket" && ln -sfn "$R/dev/socket" "$G/sock"
export PROOT_LOADER=$L/libproot-loader.so PROOT_TMP_DIR=$G/tmp
# Credential calls trapped by Android's app seccomp policy go to gdsup (proot patch 0102).
export PROOT_CRED_IOCTL=1
# Guest SELinux process attributes (proot patch 0103).
export PROOT_SELINUX_ATTR_DIR=$R/.gd/selinux-attr
mkdir -p $G/tmp
rm -rf $G/tmp/proot-* $G/tmp/gd-status-* # left by guests that were killed
# Emulated ids of guest processes (gdsup -C), shown in /proc/<pid>/status (proot patch 0109).
rm -rf $R/.gd/creds; mkdir -p $R/.gd/creds
export PROOT_CRED_DIR=$R/.gd/creds
# Apps may open only the libcutils ashmem node (/dev/ashmem<boot_id>); same device as /dev/ashmem.
ASHMEM=/dev/ashmem$(cat /proc/sys/kernel/random/boot_id)
[ -e "$ASHMEM" ] || ASHMEM=/dev/ashmem
API=$(sed -n 's/^ro.build.version.sdk=//p' "$R/system/build.prop" 2>/dev/null)
EXTRA=
# Also under its own name (Android 16's libcutils opens only /dev/ashmem<boot_id>).
if [ "$ASHMEM" != /dev/ashmem ]; then EXTRA="$EXTRA -b $ASHMEM"; fi
# Android 8 and later: single-buffer framebuffer (gdsup -1).
FB1=; [ "${API:-25}" -ge 26 ] && FB1=-1
# Android 8: stand-in xt_qtaguid (see prepare-rootfs.sh).
if [ "${API:-25}" -ge 26 ] && [ "$API" -le 28 ]; then export PROOT_QTAGUID_DIR=$R/.gd/xt_qtaguid; fi
# Android 7 to 9: ART boot images load at fixed addresses; the host kernel's huge page alignment
# of file mappings would move them (proot patch 0106 makes those mmap hints exact).
if [ "${API:-25}" -le 28 ]; then export PROOT_MMAP_HINT_EXACT=1; fi
# Android 10 and later: /apex is filled at install time; init's tmpfs and bind mounts there are
# voided (proot patch 0107).
# Android 11's linker configuration is written to /linkerconfig at boot: kept in the root
# filesystem instead of a tmpfs; init's bind mount of /linkerconfig/default over it stays.
# Shared storage: /data/media is bound at /storage/emulated and at the views vold and zygote
# would mount (sdcardfs or FUSE); their mounts there are voided. gdstub's vold reports the
# volume mounted.
STORAGE_KEEP=/storage:/mnt/runtime:/mnt/user:/mnt/pass_through:/mnt/installer:/mnt/androidwritable
export PROOT_MOUNT_KEEP=$STORAGE_KEEP
# Emulator clients (ro.kernel.qemu=1) wait in their open of the emulator pipe (proot patch 0115);
# ClipboardService would otherwise block writing clips to it.
export PROOT_OPEN_PARK=/dev/qemu_pipe:/dev/goldfish_pipe
if [ "${API:-25}" -ge 29 ]; then export PROOT_MOUNT_KEEP=/apex:$STORAGE_KEEP PROOT_TMPFS_KEEP=/linkerconfig; fi
for v in /storage/emulated /mnt/runtime/default/emulated /mnt/runtime/read/emulated /mnt/runtime/write/emulated \
	/mnt/runtime/full/emulated /mnt/user/0/emulated /mnt/pass_through/0/emulated /mnt/androidwritable/0/emulated \
	/mnt/installer/0/emulated; do
	EXTRA="$EXTRA -b $R/data/media:$v"
done
# Without cgroups, libprocessgroup makes /uid_N/pid_M directories at the guest root; their
# cgroup.procs files are /dev/null, so groups end at once (proot patch 0111). Android 13 needs
# the directories (it gives up starting a service without its group).
export PROOT_CGROUP_NULL=/uid_
# Android 16 and later make them below /sys/fs/cgroup (cgroup v2 path): a stand-in directory there.
if [ "${API:-25}" -ge 36 ]; then
	CG=$R/.gd/cgroup; rm -rf "$CG"; mkdir -p "$CG/system" "$CG/apps"
	EXTRA="$EXTRA -b $CG:/sys/fs/cgroup"; export PROOT_CGROUP_NULL=/uid_:/sys/fs/cgroup/
fi
# /proc/<pid>/cgroup shows the host's groups; libprocessgroup fails on names other than the
# stock ones (One UI: foreground_window, midground), and system_server stops on that failure.
# Other names show as foreground (proot patch 0116).
export PROOT_CGROUP_NAMES=foreground:background:system-background:top-app:restricted
# Android 11 and later: kernel version and configuration from the VINTF matrix (prepare-rootfs.sh).
KREL=; if [ -s "$R/.gd/kernel-release" ]; then KREL=$(cat "$R/.gd/kernel-release"); EXTRA="$EXTRA -b $R/.gd/config.gz:/proc/config.gz"; fi
# The phone's GPU driver in the guest (HostGpu.java): the GPU (Adreno: KGSL; Mali; PowerVR; DRM
# render nodes), the DMA-BUF heaps and the host app's buffer service.
if [ -f "$R/.gd/hostgpu.stamp" ] && [ -S "$G/gralloc" ]; then
	for d in /dev/kgsl-3d0 /dev/mali0 /dev/pvr_sync /dev/dri /dev/dma_heap; do if [ -e "$d" ]; then EXTRA="$EXTRA -b $d"; fi; done
	EXTRA="$EXTRA -b $G/gralloc:/dev/gdgralloc"
fi
# Android 9 and later: lmkd is critical and exits without kernel memory pressure events, which
# an app cannot get; gdstub takes its socket.
if [ "${API:-25}" -ge 28 ]; then EXTRA="$EXTRA -b $R/.gd/bin/gdstub:/system/bin/lmkd"; fi
# Android 15 and later: init tells its two mount name-spaces apart by /proc/self/ns/mnt and starts
# APEX services only in the second (proot patch 0113).
if [ "${API:-25}" -ge 35 ]; then export PROOT_MNTNS_ID=1; fi
# Android 14 and later: ART refuses dex files that access(W_OK) reports writable (proot patch 0112).
if [ "${API:-25}" -ge 34 ]; then export PROOT_ACCESS_RO=1; fi
# Android 17: the Connectivity module's traffic control helper aborts without /proc/net/psched,
# which apps may not read (the values of current kernels: 1 µs ticks, 1 GHz clock).
if [ "${API:-25}" -ge 37 ]; then
	mkdir -p "$R/.gd/proc-net"; echo '000003e8 00000040 000f4240 3b9aca00' > "$R/.gd/proc-net/psched"
	export PROOT_PROC_NET_DIR=$R/.gd/proc-net # proot patch 0114
fi
# Android 13 and later: a stand-in /sys/fs/bpf with the pins of the guest's BPF objects (gdsup -B).
# (Android 13: its updated Connectivity module opens netd's maps at boot.)
BPFFS=; if [ "${API:-25}" -ge 33 ]; then
	BPFFS=$R/.gd/bpffs; if [ -d "$BPFFS" ]; then chmod -R u+w "$BPFFS"; rm -rf "$BPFFS"; fi; rm -rf "$BPFFS.maps"
	mkdir -p "$BPFFS"; EXTRA="$EXTRA -b $BPFFS:/sys/fs/bpf"
fi
if [ "$1" = "--boot" ]; then
	if [ "${API:-25}" -le 25 ]; then
		set -- /init --second-stage
	elif [ "$API" -le 28 ]; then
		# The first stage passes these on; 8.x copies them into properties unchecked.
		set -- /system/bin/env INIT_SECOND_STAGE=true INIT_STARTED_AT=0 INIT_SELINUX_TOOK=0 /init
	else
		set -- /system/bin/env INIT_STARTED_AT=0 INIT_SELINUX_TOOK=0 /system/bin/init second_stage
	fi
fi
# Guest init replies to property clients that may have closed their socket; a write there
# must fail with EPIPE, not end init (proot patch 0105 drops init's SIGPIPE).
export PROOT_INIT_NO_SIGPIPE=1
# Android 10 and later: SIGCHLD handlers restart interrupted calls (proot patch 0110, see there);
# Android 7 waits on SIGCHLD interrupting a call and boots 30 s slower with it.
if [ "${API:-25}" -ge 29 ]; then export PROOT_SIGCHLD_RESTART=1; fi
# Debugging: proot's verbose log when the file proot-verbose (holding the level) exists.
PV=; [ -f "$G/proot-verbose" ] && PV="-v $(cat "$G/proot-verbose")"
# Debugging: stacks of aborting guest threads in the log (gdsup -A) while $G/abort-trace exists.
AT=; [ -f "$G/abort-trace" ] && AT=-A
exec $L/libgdsup.so ${V:+-v} -k $R/dev/kmsg -S $R/.gd/selinuxfs -r $R -l $G/sock/logdw -f $R/dev/graphics/fb0 $FB1 -C $R/.gd/creds ${KREL:+-u $KREL} ${BPFFS:+-B $BPFFS} $AT -s $G/screen.ppm -q $R/dev/qemu_pipe -c $G/control -i $R/dev/input/event0 -i $R/dev/input/event1 ${GD_DISPLAY:+-d $GD_DISPLAY} -b $R/dev/binder -b $R/dev/hwbinder -b $R/dev/vndbinder -- $L/libproot.so $PV --kill-on-exit -r $R -0 \
	-b /dev/null -b /dev/zero -b /dev/urandom -b /dev/random -b $ASHMEM:/dev/ashmem \
	-b /dev/pts -b /dev/ptmx -b /dev/tty -b /proc -b /sys -b $R/.gd/selinuxfs:/sys/fs/selinux \
	-b $R/.gd/cmdline:/proc/cmdline -b $R/.gd/empty:/proc/device-tree -b $R/.gd/empty:/sys/kernel/tracing \
	-b $R/.gd/mmap_rnd_bits:/proc/sys/vm/mmap_rnd_bits -b $R/.gd/mmap_rnd_compat_bits:/proc/sys/vm/mmap_rnd_compat_bits \
	-b $R/.gd/kptr_restrict:/proc/sys/kernel/kptr_restrict \
	-b $G/audio:/dev/gdaudio -b $G/input:/dev/gdinput $EXTRA -b $R/.gd/bin/gdstub:/system/bin/vold -b $R/.gd/bin/gdstub:/system/bin/netd -w / \
	/system/bin/env -i PATH=/system/bin:/system/xbin ANDROID_ROOT=/system ANDROID_DATA=/data \
	ANDROID_STORAGE=/storage "$@"
