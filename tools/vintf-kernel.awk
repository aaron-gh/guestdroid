# Kernel configuration that satisfies a VINTF compatibility matrix (Android 11 and later), for
# /proc/config.gz in the guest. Input: compatibility_matrix.<level>.xml; variable want: the
# kernel version to use (the last listed when empty). Output: "version X.Y.Z" on the first
# line, then CONFIG_ lines. Requirement blocks are taken when their conditions hold for an arm64
# device-tree kernel (the values in assume[]).
BEGIN {
	assume["CONFIG_ARM64"] = "y"; assume["CONFIG_OF"] = "y"; assume["CONFIG_EXT4_FS"] = "y"
	assume["CONFIG_ACPI"] = "n"; assume["CONFIG_X86"] = "n"; assume["CONFIG_ARM"] = "n"
	assume["CONFIG_IKHEADERS"] = "n"; assume["CONFIG_F2FS_FS"] = "n"
}
function val(line) { sub(/.*<value[^>]*>/, "", line); sub(/<\/value>.*/, "", line); return line }
function key(line) { sub(/.*<key>/, "", line); sub(/<\/key>.*/, "", line); return line }
/<kernel version=/ {
	v = $0; sub(/.*version="/, "", v); sub(/".*/, "", v)
	nb++; bver[nb] = v; last = v; inblock = 1; incond = 0; ok[nb] = 1; nc[nb] = 0; next
}
inblock && /<conditions>/ { incond = 1; next }
inblock && /<\/conditions>/ { incond = 0; next }
inblock && /<key>/ { k = key($0); next }
inblock && /<value/ {
	t = $0; sub(/.*type="/, "", t); sub(/".*/, "", t); x = val($0)
	if (incond) {
		have = (k in assume) ? assume[k] : "n"
		if (have != x) ok[nb] = 0
	} else {
		nc[nb]++; ck[nb, nc[nb]] = k; ct[nb, nc[nb]] = t; cv[nb, nc[nb]] = x
	}
	next
}
/<\/kernel>/ { inblock = 0 }
END {
	if (want == "") want = last
	print "version " want
	for (k in assume) if (assume[k] == "y") out[k] = "y"
	for (b = 1; b <= nb; b++) {
		if (bver[b] != want || !ok[b]) continue
		for (i = 1; i <= nc[b]; i++) {
			k = ck[b, i]; t = ct[b, i]; x = cv[b, i]
			if (t == "tristate") { if (x == "n") delete out[k]; else out[k] = x }
			else if (t == "string") out[k] = "\"" x "\""
			else out[k] = x
		}
	}
	for (k in out) print k "=" out[k]
}
