#!/bin/sh
# Mac-side: run a shell command in the running guest (gdshell). Usage: gdcmd.sh SERIAL 'command'
# Uses the chosen Android version's root filesystem; the guest linker's vDSO warning is filtered.
S=${1:?serial}; shift
printf '%s\n' "$*" | adb -s "$S" shell "timeout ${T:-30} run-as io.github.aaron_gh.guestdroid sh -c '
V=\$(sed -n \"s/.*name=.selected.>\\(.*\\)<.*/\\1/p\" shared_prefs/guestdroid.xml 2>/dev/null)
R=files/gd/rootfs; [ -n \"\$V\" ] && R=files/gd/versions/\$V/rootfs
exec \$R/.gd/bin/gdsh \$R/dev/socket/gdshell -'" | grep -v 'unused DT entry.*0x70000001'
