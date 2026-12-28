package io.github.aaron_gh.guestdroid;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.Map;
import java.util.zip.CRC32;
import java.util.zip.CheckedInputStream;
import java.util.zip.Inflater;
import java.util.zip.InflaterInputStream;

/**
 * OpenGL ES 2.0 and later for Android 8, 9 and 11 and later guests, whose SurfaceFlinger needs it and whose images
 * have no software renderer: SwiftShader from the vendor partition of Google's Android 10 image, with
 * that partition's gralloc 2.0 and composer 2.1 HALs.
 * Only vendor.img is downloaded from that archive (HTTP ranges). The libraries' libc++.so
 * dependency becomes libgdc.so, GuestDroid's shim over the guest's own libc++ (see
 * native/libgdc). Kept in GuestDroid's home for other installs.
 */
final class Renderer {
    static final String SOURCE = "system-images;android-29;default;arm64-v8a";
    static final String[] LIBS = { "libEGL_swiftshader.so", "libGLESv1_CM_swiftshader.so", "libGLESv2_swiftshader.so" };
    /** Android 10's gralloc 2.0 HALs (vendor paths), for guests whose own allocator needs the
     * emulator host: allocator service and implementation, mapper implementation (over the
     * guest's gralloc.default). */
    static final String[] GRALLOC = {
        "bin/hw/android.hardware.graphics.allocator@2.0-service",
        "lib64/hw/android.hardware.graphics.allocator@2.0-impl.so",
        "lib64/hw/android.hardware.graphics.mapper@2.0-impl.so",
        "etc/init/android.hardware.graphics.allocator@2.0-service.rc",
    };
    /** Android 10's composer 2.1 HAL (vendor paths), for guests whose image has only the AIDL
     * composer of the emulator host (Android 14 and later): service, passthrough implementation over
     * hwcomposer.gd, and the adapter libraries the implementation links. */
    static final String[] COMPOSER = {
        "bin/hw/android.hardware.graphics.composer@2.1-service",
        "lib64/hw/android.hardware.graphics.composer@2.1-impl.so",
        "lib64/libhwc2on1adapter.so",
        "lib64/libhwc2onfbadapter.so",
        "etc/init/android.hardware.graphics.composer@2.1-service.rc",
    };
    private static final String[][] SETS = { GRALLOC, COMPOSER };
    private static final String[] SET_DIRS = { "gralloc2", "composer21" };
    private static final int RETRIES = 3;

    private Renderer() {
    }

    static boolean needed(int api) {
        return api >= 26 && api != 29; // 10's image has its own
    }

    /** The Android 10 package in the catalogue, or null. */
    static Catalog.Release source(List<Catalog.Release> all) {
        for (Catalog.Release r : all) if (r.path.equals(SOURCE)) return r;
        return null;
    }

    /** Whether {@link #install} has put its files into {@code root}. */
    static boolean installedIn(File root) {
        if (!new File(root, ".gd/swiftshader/" + LIBS[0]).isFile()) return false;
        for (int i = 0; i < SETS.length; i++)
            for (String f : SETS[i]) if (!new File(root, ".gd/" + SET_DIRS[i] + "/" + f).isFile()) return false;
        return true;
    }

    /** Installs SwiftShader into {@code root}/.gd/swiftshader, the gralloc 2.0 HALs into .gd/gralloc2
     * and the composer 2.1 HAL into .gd/composer21. */
    static void install(File home, File root, Catalog.Release src, Installer.Progress progress) throws IOException {
        File cache = new File(home, "renderer/swiftshader-29-r" + src.revision);
        if (!complete(cache)) {
            File tmp = new File(home, "renderer/tmp");
            Files.delete(tmp);
            tmp.mkdirs();
            try {
                File vendor = installedVendor(home);
                if (vendor == null) {
                    File img = new File(tmp, "vendor.img");
                    downloadEntry(src, "vendor.img", img, progress);
                    progress.update(4, 0.9, null);
                    Map<String, Long> parts = Partitions.find(img);
                    Long off = parts.containsKey("vendor") ? parts.get("vendor") : parts.values().iterator().next();
                    vendor = new File(tmp, "vendor");
                    String err = Native.extractExt4(img.getPath(), off, vendor.getPath());
                    if (err != null) throw new Installer.InstallException("Cannot unpack Android 10's vendor partition: " + err);
                    img.delete();
                }
                File staged = new File(tmp, "out");
                staged.mkdirs();
                for (String lib : LIBS) {
                    File from = new File(vendor, "lib64/egl/" + lib);
                    if (!from.isFile()) throw new Installer.InstallException("Android 10's vendor partition has no " + lib + ".");
                    File to = new File(staged, lib);
                    copy(from, to);
                    Elf.renameLibrary(to, "libc++.so", "libgdc.so");
                }
                for (int i = 0; i < SETS.length; i++) {
                    for (String f : SETS[i]) {
                        File from = new File(vendor, f);
                        if (!from.isFile()) throw new Installer.InstallException("Android 10's vendor partition has no " + f + ".");
                        File to = new File(staged, SET_DIRS[i] + "/" + f);
                        to.getParentFile().mkdirs();
                        copy(from, to);
                    }
                }
                Files.delete(cache);
                cache.getParentFile().mkdirs();
                if (!staged.renameTo(cache)) throw new IOException("cannot move " + staged);
            } finally {
                Files.delete(tmp);
            }
        }
        File dest = new File(root, ".gd/swiftshader");
        dest.mkdirs();
        for (String lib : LIBS) copy(new File(cache, lib), new File(dest, lib));
        for (int i = 0; i < SETS.length; i++) {
            for (String f : SETS[i]) {
                File to = new File(root, ".gd/" + SET_DIRS[i] + "/" + f);
                to.getParentFile().mkdirs();
                copy(new File(cache, SET_DIRS[i] + "/" + f), to);
            }
        }
        progress.update(4, 1, null);
    }

    private static boolean complete(File dir) {
        for (String lib : LIBS) if (!new File(dir, lib).isFile()) return false;
        for (int i = 0; i < SETS.length; i++)
            for (String f : SETS[i]) if (!new File(dir, SET_DIRS[i] + "/" + f).isFile()) return false;
        return true;
    }

    /** The vendor directory of an installed Android 10 version, or null. */
    private static File installedVendor(File home) {
        File[] versions = Installer.versionsDir(home).listFiles();
        if (versions == null) return null;
        for (File v : versions) {
            if (!v.getName().startsWith("android-29-") || !new File(v, "installed.properties").exists()) continue;
            File vendor = new File(v, "rootfs/vendor");
            if (new File(vendor, "lib64/egl/" + LIBS[0]).isFile()) return vendor;
        }
        return null;
    }

    /** Downloads and inflates one entry of a release's zip archive, checking its CRC-32. */
    private static void downloadEntry(Catalog.Release r, String name, File out, Installer.Progress progress) throws IOException {
        for (int attempt = 0; ; attempt++) {
            try {
                // Central directory: in the last 64 KiB (no archive comment in Google's archives).
                long tailStart = Math.max(0, r.size - 65536);
                ByteBuffer tail = ByteBuffer.wrap(range(r.url, tailStart, r.size - tailStart)).order(ByteOrder.LITTLE_ENDIAN);
                int eocd = -1;
                for (int i = tail.limit() - 22; i >= 0; i--) if (tail.getInt(i) == 0x06054b50) { eocd = i; break; }
                if (eocd < 0) throw new Installer.InstallException("Android 10's archive has no zip directory.");
                long cdOffset = tail.getInt(eocd + 16) & 0xffffffffL;
                long cdSize = tail.getInt(eocd + 12) & 0xffffffffL;
                ByteBuffer cd = ByteBuffer.wrap(cdOffset >= tailStart
                        ? java.util.Arrays.copyOfRange(tail.array(), (int) (cdOffset - tailStart), (int) (cdOffset - tailStart + cdSize))
                        : range(r.url, cdOffset, cdSize)).order(ByteOrder.LITTLE_ENDIAN);
                long localOffset = -1, csize = 0, usize = 0, crc = 0;
                int method = -1;
                for (int p = 0; p + 46 <= cd.limit() && cd.getInt(p) == 0x02014b50; ) {
                    int nl = cd.getShort(p + 28) & 0xffff, el = cd.getShort(p + 30) & 0xffff, cl = cd.getShort(p + 32) & 0xffff;
                    String n = new String(cd.array(), p + 46, nl, StandardCharsets.UTF_8);
                    if (n.equals(name) || n.endsWith("/" + name)) {
                        method = cd.getShort(p + 10) & 0xffff;
                        crc = cd.getInt(p + 16) & 0xffffffffL;
                        csize = cd.getInt(p + 20) & 0xffffffffL;
                        usize = cd.getInt(p + 24) & 0xffffffffL;
                        localOffset = cd.getInt(p + 42) & 0xffffffffL;
                        break;
                    }
                    p += 46 + nl + el + cl;
                }
                if (localOffset < 0) throw new Installer.InstallException("Android 10's archive has no " + name + ".");
                if (method != 8 && method != 0) throw new Installer.InstallException(name + ": unsupported compression " + method);
                ByteBuffer lh = ByteBuffer.wrap(range(r.url, localOffset, 30)).order(ByteOrder.LITTLE_ENDIAN);
                long data = localOffset + 30 + (lh.getShort(26) & 0xffff) + (lh.getShort(28) & 0xffff);
                HttpURLConnection c = open(r.url, data, csize);
                final long total = csize;
                try (InputStream raw = new CountingInput(c.getInputStream(), n -> {
                    if (progress.cancelled()) throw new IOException("cancelled");
                    progress.update(4, 0.9 * n / total, Format.size(n) + " of " + Format.size(total));
                })) {
                    InputStream body = method == 8 ? new InflaterInputStream(raw, new Inflater(true), 1 << 16) : raw;
                    CheckedInputStream checked = new CheckedInputStream(body, new CRC32());
                    SparseImage.write(checked, out, n -> { });
                    // Drain what the sparse writer left unread, for the CRC.
                    byte[] buf = new byte[1 << 16];
                    while (checked.read(buf) > 0) { }
                    if (checked.getChecksum().getValue() != crc) {
                        throw new Installer.InstallException("The download of Android 10's vendor partition was damaged on the way. Try again.");
                    }
                }
                return;
            } catch (Installer.InstallException e) {
                throw e;
            } catch (IOException e) {
                if (progress.cancelled()) throw new Installer.InstallException("Cancelled.");
                if (attempt >= RETRIES) throw e;
            }
        }
    }

    private static HttpURLConnection open(String url, long start, long length) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(30000);
        c.setReadTimeout(60000);
        c.setRequestProperty("Accept-Encoding", "identity"); // ranges of the file, not of a gzip encoding
        c.setRequestProperty("Range", "bytes=" + start + "-" + (start + length - 1));
        if (c.getResponseCode() != 206) {
            throw new IOException("HTTP " + c.getResponseCode() + " for bytes " + start + "-" + (start + length - 1) + " of " + url);
        }
        return c;
    }

    private static byte[] range(String url, long start, long length) throws IOException {
        HttpURLConnection c = open(url, start, length);
        byte[] b = new byte[(int) length];
        try (InputStream in = c.getInputStream()) {
            int off = 0, n;
            while (off < b.length && (n = in.read(b, off, b.length - off)) > 0) off += n;
            if (off != b.length) throw new IOException("short read");
        }
        return b;
    }

    private static void copy(File from, File to) throws IOException {
        try (InputStream in = new FileInputStream(from); OutputStream out = new FileOutputStream(to)) {
            byte[] buf = new byte[1 << 16];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        }
    }

    interface ByteCount {
        void bytes(long n) throws IOException;
    }

    /** Reports the bytes read so far. */
    private static final class CountingInput extends java.io.FilterInputStream {
        private final ByteCount report;
        private long n;

        CountingInput(InputStream in, ByteCount report) {
            super(in);
            this.report = report;
        }

        @Override
        public int read() throws IOException {
            int b = super.read();
            if (b >= 0) report.bytes(++n);
            return b;
        }

        @Override
        public int read(byte[] b, int off, int len) throws IOException {
            int r = super.read(b, off, len);
            if (r > 0) report.bytes(n += r);
            return r;
        }
    }

    /** ELF64 dynamic string edits. */
    static final class Elf {
        private Elf() {
        }

        /** Renames a library in .dynstr (DT_NEEDED, DT_SONAME); the names must have the same length. */
        static void renameLibrary(File f, String from, String to) throws IOException {
            byte[] old = (from + "\0").getBytes(StandardCharsets.US_ASCII);
            byte[] neu = (to + "\0").getBytes(StandardCharsets.US_ASCII);
            if (old.length != neu.length) throw new IllegalArgumentException("names differ in length");
            try (RandomAccessFile raf = new RandomAccessFile(f, "rw")) {
                byte[] data = new byte[(int) raf.length()];
                raf.readFully(data);
                ByteBuffer b = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
                if (b.getInt(0) != 0x464c457f || data[4] != 2) throw new IOException(f.getName() + " is not a 64-bit ELF file");
                long shoff = b.getLong(0x28);
                int shentsize = b.getShort(0x3a) & 0xffff, shnum = b.getShort(0x3c) & 0xffff, shstrndx = b.getShort(0x3e) & 0xffff;
                long names = b.getLong((int) (shoff + (long) shstrndx * shentsize + 24));
                for (int i = 0; i < shnum; i++) {
                    int sh = (int) (shoff + (long) i * shentsize);
                    int nameOff = (int) (names + b.getInt(sh));
                    if (!".dynstr".equals(cstring(data, nameOff))) continue;
                    int off = (int) b.getLong(sh + 24), size = (int) b.getLong(sh + 32);
                    for (int p = off; p + old.length <= off + size; p++) {
                        if ((p == off || data[p - 1] == 0) && matches(data, p, old)) {
                            System.arraycopy(neu, 0, data, p, neu.length);
                            raf.seek(p);
                            raf.write(neu);
                        }
                    }
                }
            }
        }

        private static boolean matches(byte[] d, int p, byte[] s) {
            for (int i = 0; i < s.length; i++) if (d[p + i] != s[i]) return false;
            return true;
        }

        private static String cstring(byte[] d, int p) {
            int e = p;
            while (e < d.length && d[e] != 0) e++;
            return new String(d, p, e - p, StandardCharsets.US_ASCII);
        }
    }
}
