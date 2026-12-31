package io.github.aaron_gh.guestdroid;

import android.os.Build;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * The phone's own GPU driver in the guest.
 *
 * <p>The driver (EGL and GLES from /vendor/lib64/egl, Vulkan and the IMapper 5 mapper from
 * /vendor/lib64/hw) is copied into the guest's /vendor/lib64 with the vendor libraries it needs:
 * those it links, and those and the /vendor/etc and /odm/etc files it names (it loads them at run
 * time). Copies whose names the guest's vendor libraries also use get other names of the same
 * length (lib* to lgd*, others' first letter to g), in the copies' dynamic string tables too, so
 * both sets load side by side. Graphics buffers come from the phone's allocator (libgdhost's buffer
 * service, gralloc.gdhost.so and the guest allocator), so the driver can use them.
 *
 * <p>The driver uses the guest's system libraries (libc, libnativewindow, libbinder_ndk, ...):
 * it is installed only if they define every symbol version and symbol it needs from them, so the
 * newer the phone's vendor software, the newer the oldest guest that can use it.
 */
final class HostGpu {
    private static final String TAG = "GuestDroid";
    private static final File VENDOR = new File("/vendor/lib64");
    /** GPU device nodes of the drivers GuestDroid knows (Adreno, Mali, PowerVR, DRM render nodes). */
    static final String[] DEVICES = { "/dev/kgsl-3d0", "/dev/mali0", "/dev/pvr_sync", "/dev/dri/renderD128" };
    /** Phone properties drivers and mappers read, set in the guest too (prefixes and names). */
    private static final String[] PROPS = { "vendor.gralloc.", "vendor.gpu.", "ro.vendor.gpu.", "vendor.mali.",
            "ro.vendor.mali.", "persist.vendor.mali.", "vendor.pvr.", "ro.opengles.version" };
    /** Where the guest's system libraries are, below its root. */
    private static final String[] GUEST_LIBS = { "apex/com.android.runtime/lib64/bionic", "system/lib64" };
    /**
     * The oldest guest API level GuestDroid offers the driver (gralloc.gdhost.so serves libui from
     * Android 7); whether the guest's system libraries suffice is checked when it is installed.
     */
    static final int MIN_API = 24;
    /** Version of the installation format (in the stamp): a change reinstalls. */
    private static final int FORMAT = 8;

    /** What the guest is told about the installed driver (prepare-rootfs.sh's GD_HOST_* variables). */
    static final class Driver {
        final String egl, vulkan, mapper;
        /** "name=value" pairs separated by spaces. */
        final String props;

        Driver(String egl, String vulkan, String mapper, String props) {
            this.egl = egl;
            this.vulkan = vulkan;
            this.mapper = mapper;
            this.props = props;
        }
    }

    private HostGpu() {
    }

    /** The phone's driver if GuestDroid can use one, else null. */
    static Driver available() {
        boolean device = false;
        for (String d : DEVICES) device |= new File(d).exists();
        if (!device) return null;
        String egl = prop("ro.hardware.egl"), vulkan = prop("ro.hardware.vulkan");
        if (egl.isEmpty() || !new File(VENDOR, "egl/libGLESv2_" + egl + ".so").canRead()) {
            // Drivers with one library for EGL and GLES (libGLES_<name>.so).
            if (egl.isEmpty() || !new File(VENDOR, "egl/libGLES_" + egl + ".so").canRead()) return null;
        }
        if (!vulkan.isEmpty() && !new File(VENDOR, "hw/vulkan." + vulkan + ".so").canRead()) vulkan = "";
        List<String> mappers = new ArrayList<>();
        String[] hw = new File(VENDOR, "hw").list();
        if (hw != null) {
            for (String n : hw) if (n.startsWith("mapper.") && n.endsWith(".so")) mappers.add(n.substring(7, n.length() - 3));
        }
        String gralloc = prop("ro.hardware.gralloc");
        String mapper = mappers.size() == 1 ? mappers.get(0) : mappers.contains(gralloc) ? gralloc : null;
        if (mapper == null) return null; // no IMapper 5, or more than one and none named
        return new Driver(egl, vulkan, mapper, props());
    }

    /** The phone's values of {@link #PROPS} (getprop's "[name]: [value]" lines). */
    private static String props() {
        StringBuilder out = new StringBuilder();
        try {
            Process p = new ProcessBuilder("/system/bin/getprop").redirectErrorStream(true).start();
            try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                String line;
                while ((line = r.readLine()) != null) {
                    int a = line.indexOf("]: [");
                    if (!line.startsWith("[") || a < 0 || !line.endsWith("]")) continue;
                    String name = line.substring(1, a), value = line.substring(a + 4, line.length() - 1);
                    if (value.isEmpty() || !value.matches("[A-Za-z0-9._,:-]+")) continue;
                    for (String w : PROPS) {
                        if (w.endsWith(".") ? name.startsWith(w) : name.equals(w)) {
                            out.append(out.length() == 0 ? "" : " ").append(name).append('=').append(value);
                            break;
                        }
                    }
                }
                p.waitFor();
            }
        } catch (IOException | InterruptedException ignored) {
        }
        return out.toString();
    }

    /**
     * Copies the driver into {@code root}'s /vendor unless the copy there is from this phone build.
     * Returns false (and leaves no copy) when the guest's system libraries lack what the driver
     * needs, or on failure.
     */
    static boolean install(File root, Driver d, int api) {
        File gd = new File(root, ".gd");
        File list = new File(gd, "hostgpu.list");
        File stampFile = new File(gd, "hostgpu.stamp");
        File refused = new File(gd, "hostgpu.refused");
        String stamp = FORMAT + " " + Build.FINGERPRINT + " " + d.egl + " " + d.vulkan + " " + d.mapper + " " + api;
        try {
            if (stampFile.isFile() && readText(stampFile).trim().equals(stamp) && list.isFile()) return true;
            if (refused.isFile() && readText(refused).startsWith(stamp + "\n")) return false;
            remove(root);
            Map<String, Elf> files = new java.util.TreeMap<>();
            Map<String, String> links = new java.util.TreeMap<>();
            Set<String> etc = new LinkedHashSet<>();
            collect(d, files, links, etc);
            Set<String> shims = new HashSet<>();
            String missing = missing(root, files, shims, api);
            if (missing != null) {
                Log.i(TAG, "Phone GPU driver not usable in this guest: " + missing);
                writeText(refused, stamp + "\n" + missing + "\n");
                return false;
            }
            refused.delete();
            File dest = new File(root, "vendor/lib64");
            // Names the guest's libraries use already: anywhere a guest process may find them (VNDK
            // libraries are in an APEX before Android 14), and those prepare-rootfs.sh puts in
            // /vendor/lib64 (Android 10's gralloc 2.0 and composer 2.1 HALs, libhidltransport).
            List<File> theirs = new ArrayList<>(Arrays.asList(dest, new File(root, "odm/lib64"), new File(root, "system/lib64"),
                    new File(root, "system_ext/lib64"), new File(root, "product/lib64"), new File(gd, "gralloc2/lib64"),
                    new File(gd, "composer21/lib64"), new File(gd, "lib")));
            File[] apexes = new File(root, "apex").listFiles();
            if (apexes != null) for (File a : apexes) theirs.add(new File(a, "lib64"));
            Set<String> clash = new HashSet<>();
            for (String f : files.keySet()) {
                if (f.indexOf('/') >= 0) continue;
                for (File dir : theirs) if (new File(dir, f).exists()) clash.add(f);
            }
            List<String> installed = new ArrayList<>();
            // The phone's mapper goes in as gapper.<suffix>.so, and GuestDroid's wrapper takes its name:
            // it imports the handles of guests whose libui maps buffers through gralloc 0 to 4.
            String mapperName = "mapper." + d.mapper + ".so", mapperPath = "hw/" + mapperName;
            File wrapper = new File(gd, "lib/mapper.gdwrap.so");
            if (!wrapper.isFile()) throw new IOException("no " + wrapper);
            for (Map.Entry<String, Elf> e : files.entrySet()) {
                String f = e.getKey();
                boolean top = f.indexOf('/') < 0;
                String out = top && clash.contains(f) ? renamed(f) : f;
                if (f.equals(mapperPath)) {
                    out = "hw/" + renamed(mapperName);
                    rename(e.getValue().data, mapperName, renamed(mapperName));
                }
                File o = new File(dest, out);
                if (!top && o.exists()) continue; // the guest's own egl/ or hw/ module of that name
                byte[] b = e.getValue().data;
                for (String c : clash) rename(b, c, renamed(c));
                for (String c : shims) rename(b, c, renamed(c));
                // Android 9 and 10: the linker knows RELR relocations only by the Android tags.
                if (api < 30) retagRelr(b);
                o.getParentFile().mkdirs();
                java.nio.file.Files.write(o.toPath(), b);
                o.setReadable(true, false);
                installed.add("lib64/" + out);
            }
            for (String c : shims) {
                File o = new File(dest, renamed(c));
                java.nio.file.Files.copy(new File(gd, "lib/" + renamed(c)).toPath(), o.toPath(),
                        java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                o.setReadable(true, false);
                installed.add("lib64/" + renamed(c));
            }
            File w = new File(dest, mapperPath);
            java.nio.file.Files.copy(wrapper.toPath(), w.toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
            w.setReadable(true, false);
            installed.add("lib64/" + mapperPath);
            for (Map.Entry<String, String> l : links.entrySet()) {
                File o = new File(dest, l.getKey());
                if (o.exists() || java.nio.file.Files.isSymbolicLink(o.toPath())) continue;
                java.nio.file.Files.createSymbolicLink(o.toPath(), new File(l.getValue()).toPath());
                installed.add("lib64/" + l.getKey());
            }
            for (String path : etc) {
                // /vendor/etc/... or /odm/etc/... of the phone, at /vendor/etc/... in the guest.
                String rel = path.substring(path.indexOf("/etc/") + 1);
                File o = new File(root, "vendor/" + rel);
                if (o.exists()) continue;
                o.getParentFile().mkdirs();
                java.nio.file.Files.copy(new File(path).toPath(), o.toPath());
                o.setReadable(true, false);
                installed.add(rel);
            }
            writeText(list, String.join("\n", installed) + "\n");
            writeText(stampFile, stamp + "\n");
            Log.i(TAG, "Phone GPU driver: " + installed.size() + " files, " + clash.size() + " libraries renamed"
                    + (shims.isEmpty() ? "" : ", compatibility libraries for " + shims));
            return true;
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "Phone GPU driver not installed: " + e);
            remove(root);
            return false;
        }
    }

    /** Removes an earlier copy of the driver from {@code root}. */
    static void remove(File root) {
        File gd = new File(root, ".gd");
        File list = new File(gd, "hostgpu.list");
        if (list.isFile()) {
            try {
                for (String f : readText(list).split("\n")) {
                    if (f.isEmpty() || f.contains("..")) continue;
                    // Paths under /vendor (lists before format 2: under /vendor/lib64).
                    new File(root, f.startsWith("lib64/") || f.startsWith("etc/") ? "vendor/" + f : "vendor/lib64/" + f).delete();
                }
            } catch (IOException ignored) {
            }
        }
        list.delete();
        new File(gd, "hostgpu.stamp").delete();
    }

    /** lib* to lgd*; others: first letter to g. Same length, so names in place in the string tables. */
    static String renamed(String name) {
        return name.startsWith("lib") ? "lgd" + name.substring(3) : "g" + name.substring(1);
    }

    /** A library of the phone's /vendor/lib64 by name: in lib64 itself, egl/ or hw/ (path below lib64). */
    private static String vendorPath(String name) {
        if (new File(VENDOR, name).isFile()) return name;
        if (new File(VENDOR, "egl/" + name).isFile()) return "egl/" + name;
        if (new File(VENDOR, "hw/" + name).isFile()) return "hw/" + name;
        return null;
    }

    /**
     * The driver's files: the EGL, Vulkan and mapper libraries and, recursively, the vendor libraries
     * they link or name, by path below /vendor/lib64; and the readable /vendor/etc and /odm/etc files
     * they name.
     */
    private static void collect(Driver d, Map<String, Elf> out, Map<String, String> links, Set<String> etc) throws IOException {
        ArrayDeque<String> todo = new ArrayDeque<>();
        String[] egl = new File(VENDOR, "egl").list();
        if (egl != null) for (String n : egl) todo.add("egl/" + n);
        if (!d.vulkan.isEmpty()) todo.add("hw/vulkan." + d.vulkan + ".so");
        todo.add("hw/mapper." + d.mapper + ".so");
        while (!todo.isEmpty()) {
            String f = todo.poll();
            if (out.containsKey(f) || links.containsKey(f)) continue;
            File src = new File(VENDOR, f);
            if (java.nio.file.Files.isSymbolicLink(src.toPath())) {
                // A link within /vendor/lib64 (Adreno: libGLESv2_adreno.so to egl/): the same link in the
                // guest, so the library loads once whichever name a caller uses.
                String target = java.nio.file.Files.readSymbolicLink(src.toPath()).toString();
                String resolved = new File(src.getParentFile(), target).getCanonicalPath();
                String base = VENDOR.getCanonicalPath() + "/";
                if (target.startsWith("/") || !resolved.startsWith(base)) continue;
                links.put(f, target);
                todo.add(resolved.substring(base.length()));
                continue;
            }
            if (!src.canRead()) continue;
            Elf e = new Elf(java.nio.file.Files.readAllBytes(src.toPath()));
            if (!e.valid) continue;
            out.put(f, e);
            Set<String> names = new LinkedHashSet<>(e.needed);
            for (String s : e.strings()) {
                if (s.endsWith(".so") && s.indexOf('/') < 0) names.add(s);
                else if ((s.startsWith("/vendor/etc/") || s.startsWith("/odm/etc/")) && !s.contains("..")
                        && new File(s).isFile() && new File(s).canRead()) etc.add(s);
            }
            for (String n : names) {
                String p = vendorPath(n);
                if (p != null && !out.containsKey(p)) todo.add(p);
            }
        }
    }

    /**
     * What the driver needs from the guest's system libraries that they lack (a description), or
     * null: libraries, symbol versions, and symbols without a version. A GuestDroid compatibility
     * library (.gd/lib/lgd*.so: lgdbinder_ndk.so for libbinder_ndk.so) supplies what a guest library
     * lacks when it defines the missing symbols and every version the driver names for that
     * library; the names of the guest libraries it stands in for go into {@code shims}.
     */
    private static String missing(File root, Map<String, Elf> files, Set<String> shims, int api) throws IOException {
        Set<String> own = new HashSet<>(), defined = new HashSet<>();
        if (api < 29) {
            for (Map.Entry<String, Elf> e : files.entrySet()) {
                if (e.getValue().tls) return "thread-local storage (Android 10 and later) in " + e.getKey();
            }
        }
        for (Map.Entry<String, Elf> e : files.entrySet()) {
            own.add(new File(e.getKey()).getName());
            defined.addAll(e.getValue().defined);
        }
        Map<String, Elf> guest = new HashMap<>(), shim = new HashMap<>();
        Set<String> lacking = new LinkedHashSet<>();
        // Symbols of the guest libraries the driver links (all of them: the process has them loaded).
        Set<String> fromGuest = new HashSet<>();
        for (Elf f : files.values()) {
            for (String n : f.needed) {
                if (own.contains(n)) continue;
                Elf g = guestLib(root, n, guest);
                if (g == null) lacking.add(n);
                else fromGuest.addAll(g.defined);
            }
        }
        // Versioned symbols: the guest library's version, or else the compatibility library's symbol.
        Map<String, Set<String>> versionsByLib = new HashMap<>();
        for (Elf f : files.values()) {
            for (Map.Entry<String, Set<String>> v : f.versionsNeeded.entrySet()) {
                if (!own.contains(v.getKey())) versionsByLib.computeIfAbsent(v.getKey(), x -> new HashSet<>()).addAll(v.getValue());
            }
        }
        Set<String> unresolved = new LinkedHashSet<>();
        for (Elf f : files.values()) {
            for (String[] u : f.undefinedVersioned) {
                String sym = u[0], lib = u[1], ver = u[2];
                if (own.contains(lib)) continue;
                Elf g = guestLib(root, lib, guest);
                // Absent: reported above. Without version definitions, the linker takes its
                // symbols for any version.
                if (g == null || g.versionsDefined.isEmpty() || g.versionsDefined.contains(ver)) continue;
                Elf c = shimLib(root, lib, shim);
                if (c != null && c.defined.contains(sym) && c.versionsDefined.containsAll(versionsByLib.get(lib))) {
                    shims.add(lib);
                } else {
                    unresolved.add(lib + " " + ver + " " + sym);
                }
            }
        }
        lacking.addAll(unresolved);
        for (Elf f : files.values()) {
            for (String s : f.undefinedUnversioned) {
                if (!defined.contains(s) && !fromGuest.contains(s)) lacking.add(s);
            }
        }
        if (lacking.isEmpty()) return null;
        shims.clear();
        List<String> l = new ArrayList<>(lacking);
        return String.join(", ", l.subList(0, Math.min(12, l.size()))) + (l.size() > 12 ? " (" + l.size() + " in all)" : "");
    }

    /** GuestDroid's compatibility library for the guest library {@code name}, or null. */
    private static Elf shimLib(File root, String name, Map<String, Elf> cache) throws IOException {
        if (cache.containsKey(name)) return cache.get(name);
        File f = new File(root, ".gd/lib/" + renamed(name));
        Elf e = f.isFile() ? new Elf(java.nio.file.Files.readAllBytes(f.toPath())) : null;
        if (e != null && !e.valid) e = null;
        cache.put(name, e);
        return e;
    }

    /** The guest's system library {@code name} (symbolic links resolved inside the guest), or null. */
    private static Elf guestLib(File root, String name, Map<String, Elf> cache) throws IOException {
        if (cache.containsKey(name)) return cache.get(name);
        Elf found = null;
        for (String dir : GUEST_LIBS) {
            File f = new File(root, dir + "/" + name);
            for (int i = 0; i < 8 && java.nio.file.Files.isSymbolicLink(f.toPath()); i++) {
                String t = java.nio.file.Files.readSymbolicLink(f.toPath()).toString();
                f = t.startsWith("/") ? new File(root, t) : new File(f.getParentFile(), t);
            }
            if (f.isFile()) {
                Elf e = new Elf(java.nio.file.Files.readAllBytes(f.toPath()));
                if (e.valid) {
                    found = e;
                    break;
                }
            }
        }
        cache.put(name, found);
        return found;
    }

    /** Replaces {@code from} with {@code to} (same length) where it is a whole string in .dynstr. */
    static int rename(byte[] b, String from, String to) {
        byte[] f = (from + "\0").getBytes(StandardCharsets.UTF_8), t = (to + "\0").getBytes(StandardCharsets.UTF_8);
        if (f.length != t.length) throw new IllegalArgumentException(from + " and " + to + " differ in length");
        Elf e = new Elf(b);
        if (!e.valid || e.dynstrOff < 0) return 0;
        int count = 0;
        for (int p = e.dynstrOff; p + f.length <= e.dynstrEnd; p++) {
            if ((p == e.dynstrOff || b[p - 1] == 0) && Arrays.equals(Arrays.copyOfRange(b, p, p + f.length), f)) {
                System.arraycopy(t, 0, b, p, t.length);
                count++;
                p += f.length - 1;
            }
        }
        return count;
    }

    /**
     * DT_RELR, DT_RELRSZ and DT_RELRENT (Android 11's linker and later) to DT_ANDROID_RELR and its
     * companions (Android 9 and later): the same table. Returns the number of tags changed.
     */
    static int retagRelr(byte[] b) {
        ByteBuffer e = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN);
        if (b.length < 64 || e.getInt(0) != 0x464c457f || b[4] != 2) return 0;
        int shoff = (int) e.getLong(0x28), shentsize = e.getShort(0x3A) & 0xffff, shnum = e.getShort(0x3C) & 0xffff;
        int count = 0;
        for (int i = 0; i < shnum; i++) {
            int sh = shoff + i * shentsize;
            if (e.getInt(sh + 4) != 6 /* SHT_DYNAMIC */) continue;
            int off = (int) e.getLong(sh + 24), size = (int) e.getLong(sh + 32);
            for (int p = off; p + 16 <= off + size; p += 16) {
                long tag = e.getLong(p);
                if (tag == 0) break;
                long to = tag == 36 ? 0x6FFFE000L : tag == 35 ? 0x6FFFE001L : tag == 37 ? 0x6FFFE003L : 0;
                if (to != 0) {
                    e.putLong(p, to);
                    count++;
                }
            }
        }
        return count;
    }

    /** The parts of an ELF64 little-endian shared library that matter here. */
    static final class Elf {
        final byte[] data;
        boolean valid;
        int dynstrOff = -1, dynstrEnd = -1;
        final List<String> needed = new ArrayList<>();
        /** Global symbols defined, without their versions. */
        final Set<String> defined = new HashSet<>();
        /** Undefined non-weak symbols without a version. */
        final Set<String> undefinedUnversioned = new HashSet<>();
        /** Undefined non-weak symbols with a version: symbol, library, version. */
        final List<String[]> undefinedVersioned = new ArrayList<>();
        /** Library name to the version names needed from it. */
        final Map<String, Set<String>> versionsNeeded = new HashMap<>();
        final Set<String> versionsDefined = new HashSet<>();
        /** Has thread-local storage (PT_TLS), which the linker supports from Android 10. */
        boolean tls;

        private static final int SHT_DYNSYM = 11, SHT_DYNAMIC = 6, SHT_GNU_VERDEF = 0x6ffffffd,
                SHT_GNU_VERNEED = 0x6ffffffe, SHT_GNU_VERSYM = 0x6fffffff;

        Elf(byte[] b) {
            data = b;
            try {
                parse(ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN));
            } catch (IndexOutOfBoundsException | IllegalArgumentException e) {
                valid = false;
            }
        }

        private void parse(ByteBuffer e) {
            if (data.length < 64 || e.getInt(0) != 0x464c457f || data[4] != 2 || data[5] != 1) return;
            int phoff = (int) e.getLong(0x20), phentsize = e.getShort(0x36) & 0xffff, phnum = e.getShort(0x38) & 0xffff;
            for (int i = 0; i < phnum; i++) if (e.getInt(phoff + i * phentsize) == 7 /* PT_TLS */) tls = true;
            int shoff = (int) e.getLong(0x28), shentsize = e.getShort(0x3A) & 0xffff, shnum = e.getShort(0x3C) & 0xffff;
            int dynsym = -1, versym = -1, verneed = -1, verdef = -1, dynamic = -1;
            for (int i = 0; i < shnum; i++) {
                int type = e.getInt(shoff + i * shentsize + 4);
                if (type == SHT_DYNSYM) dynsym = i;
                else if (type == SHT_GNU_VERSYM) versym = i;
                else if (type == SHT_GNU_VERNEED) verneed = i;
                else if (type == SHT_GNU_VERDEF) verdef = i;
                else if (type == SHT_DYNAMIC) dynamic = i;
            }
            if (dynamic < 0) return;
            int strSec = e.getInt(shoff + dynamic * shentsize + 40);
            int str = (int) e.getLong(shoff + strSec * shentsize + 24);
            dynstrOff = str;
            dynstrEnd = str + (int) e.getLong(shoff + strSec * shentsize + 32);
            int dOff = (int) e.getLong(shoff + dynamic * shentsize + 24), dSize = (int) e.getLong(shoff + dynamic * shentsize + 32);
            for (int p = dOff; p + 16 <= dOff + dSize; p += 16) {
                long tag = e.getLong(p);
                if (tag == 0) break;
                if (tag == 1) needed.add(cstring(data, str + (int) e.getLong(p + 8)));
            }
            Map<Integer, String> verLib = new HashMap<>(), verName = new HashMap<>();
            if (verneed >= 0) {
                int s = shoff + verneed * shentsize;
                int vstr = (int) e.getLong(shoff + e.getInt(s + 40) * shentsize + 24);
                int p = (int) e.getLong(s + 24);
                for (int n = 0; n < 512; n++) {
                    int cnt = e.getShort(p + 2) & 0xffff, file = e.getInt(p + 4), aux = e.getInt(p + 8), next = e.getInt(p + 12);
                    String lib = cstring(data, vstr + file);
                    int a = p + aux;
                    for (int k = 0; k < cnt; k++) {
                        int other = e.getShort(a + 6) & 0xffff;
                        String name = cstring(data, vstr + e.getInt(a + 8));
                        verLib.put(other, lib);
                        verName.put(other, name);
                        versionsNeeded.computeIfAbsent(lib, x -> new HashSet<>()).add(name);
                        int an = e.getInt(a + 12);
                        if (an == 0) break;
                        a += an;
                    }
                    if (next == 0) break;
                    p += next;
                }
            }
            if (verdef >= 0) {
                int s = shoff + verdef * shentsize;
                int vstr = (int) e.getLong(shoff + e.getInt(s + 40) * shentsize + 24);
                int p = (int) e.getLong(s + 24);
                for (int n = 0; n < 512; n++) {
                    int aux = e.getInt(p + 12), next = e.getInt(p + 16);
                    versionsDefined.add(cstring(data, vstr + e.getInt(p + aux)));
                    if (next == 0) break;
                    p += next;
                }
            }
            if (dynsym >= 0) {
                int s = shoff + dynsym * shentsize;
                int symOff = (int) e.getLong(s + 24), symSize = (int) e.getLong(s + 32);
                int sstr = (int) e.getLong(shoff + e.getInt(s + 40) * shentsize + 24);
                int vs = versym >= 0 ? (int) e.getLong(shoff + versym * shentsize + 24) : -1;
                for (int i = 1; i * 24 + 24 <= symSize; i++) {
                    int q = symOff + i * 24;
                    int name = e.getInt(q), info = data[q + 4] & 0xff, shndx = e.getShort(q + 6) & 0xffff;
                    int bind = info >> 4;
                    if (name == 0) continue;
                    String sym = cstring(data, sstr + name);
                    if (shndx != 0) {
                        if (bind == 1 || bind == 2) defined.add(sym);
                    } else if (bind == 1) {
                        int ver = vs >= 0 ? e.getShort(vs + i * 2) & 0x7fff : 0;
                        if (ver < 2 || !verName.containsKey(ver)) undefinedUnversioned.add(sym);
                        else undefinedVersioned.add(new String[] { sym, verLib.get(ver), verName.get(ver) });
                    }
                }
            }
            valid = true;
        }

        /** Printable runs of 4 or more characters (C strings). */
        List<String> strings() {
            List<String> out = new ArrayList<>();
            int start = -1;
            for (int i = 0; i < data.length; i++) {
                int c = data[i] & 0xff;
                if (c >= 0x20 && c < 0x7f) {
                    if (start < 0) start = i;
                } else {
                    if (start >= 0 && c == 0 && i - start >= 4 && i - start < 256) {
                        out.add(new String(data, start, i - start, StandardCharsets.US_ASCII));
                    }
                    start = -1;
                }
            }
            return out;
        }
    }

    private static String readText(File f) throws IOException {
        return new String(java.nio.file.Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
    }

    private static void writeText(File f, String s) throws IOException {
        java.nio.file.Files.write(f.toPath(), s.getBytes(StandardCharsets.UTF_8));
    }

    private static String cstring(byte[] b, int off) {
        int end = off;
        while (end < b.length && b[end] != 0) end++;
        return new String(b, off, end - off, StandardCharsets.UTF_8);
    }

    private static String prop(String name) {
        try {
            Process p = new ProcessBuilder("/system/bin/getprop", name).redirectErrorStream(true).start();
            try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                String s = r.readLine();
                p.waitFor();
                return s == null ? "" : s.trim();
            }
        } catch (IOException | InterruptedException e) {
            return "";
        }
    }
}
