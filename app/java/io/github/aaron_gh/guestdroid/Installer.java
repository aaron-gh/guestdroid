package io.github.aaron_gh.guestdroid;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Enumeration;
import java.util.Map;
import java.util.Properties;
import java.util.zip.GZIPInputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Downloads a system image archive (resuming a partial download), checks its SHA-1, and unpacks
 * its partition images into a guest root filesystem: the ramdisk at the root, system.img at
 * /system (or at the root for system-as-root images), vendor.img at /vendor.
 */
final class Installer {
    interface Progress {
        /** step: 1 download, 2 check, 3 unpack, 4 graphics renderer; fraction 0..1 within the step. */
        void update(int step, double fraction, String detail);

        boolean cancelled();
    }

    static final class InstallException extends IOException {
        InstallException(String message) {
            super(message);
        }
    }

    private static final int RETRIES = 5;

    private Installer() {
    }

    static File versionsDir(File home) {
        return new File(home, "versions");
    }

    static File versionDir(File home, String id) {
        return new File(versionsDir(home), id);
    }

    static File rootfs(File home, String id) {
        return new File(versionDir(home, id), "rootfs");
    }

    static boolean installed(File home, String id) {
        return new File(versionDir(home, id), "installed.properties").exists();
    }

    /** Removes what failed or interrupted installs left: unfinished versions and downloads. */
    static void removeLeftovers(File home) {
        File[] dirs = versionsDir(home).listFiles();
        if (dirs != null) for (File d : dirs) if (!installed(home, d.getName())) Files.delete(d);
        File[] dl = new File(home, "downloads").listFiles();
        if (dl != null) for (File f : dl) Files.delete(f);
    }

    static Properties info(File home, String id) {
        Properties p = new Properties();
        try (InputStream in = new FileInputStream(new File(versionDir(home, id), "installed.properties"))) {
            p.load(in);
        } catch (IOException ignored) {
        }
        return p;
    }

    /** {@code renderer}: the release providing the graphics renderer, when {@link Renderer#needed}. */
    static void install(File home, Catalog.Release r, Catalog.Release renderer, Progress progress) throws IOException {
        if (Renderer.needed(r.api) && renderer == null) {
            throw new InstallException("Google's list of Android versions has no Android 10 image, which "
                    + "provides the graphics renderer for " + Versions.name(r.apiLevel) + ".");
        }
        File dir = versionDir(home, r.id());
        File downloads = new File(home, "downloads");
        downloads.mkdirs();
        long free = home.getUsableSpace();
        File zip = new File(downloads, r.id() + "-r" + r.revision + ".zip");
        long need = (zip.exists() ? 0 : r.size) + r.size * 3;
        if (free < need) {
            throw new InstallException("Not enough storage: installing " + r.describe() + " needs "
                    + Format.size(need) + "; " + Format.size(free) + " is free.");
        }
        boolean complete = false;
        try {
            download(r, zip, progress);
            verify(r, zip, progress);
            Files.delete(dir);
            dir.mkdirs();
            File root = new File(dir, "rootfs.partial");
            root.mkdirs();
            unpack(zip, root, progress);
            if (Renderer.needed(r.api)) Renderer.install(home, root, renderer, progress);
            File done = new File(dir, "rootfs");
            if (!root.renameTo(done)) throw new IOException("cannot rename " + root);
            complete = true;
        } finally {
            if (!complete) {
                // A failed or cancelled install leaves nothing behind: the download and the
                // partly unpacked files can take several GB.
                Files.delete(dir);
                zip.delete();
                new File(zip.getPath() + ".part").delete();
            }
        }
        Properties p = new Properties();
        p.setProperty("apiLevel", r.apiLevel);
        p.setProperty("tag", r.tag);
        p.setProperty("revision", Integer.toString(r.revision));
        p.setProperty("sha1", r.sha1);
        p.setProperty("description", r.describe());
        try (java.io.OutputStream out = new java.io.FileOutputStream(new File(dir, "installed.properties"))) {
            p.store(out, null);
        }
        zip.delete();
    }

    private static void download(Catalog.Release r, File zip, Progress progress) throws IOException {
        File part = new File(zip.getPath() + ".part");
        if (zip.exists() && zip.length() == r.size) return;
        for (int attempt = 0; ; attempt++) {
            long have = part.exists() ? part.length() : 0;
            if (have >= r.size) break;
            try {
                HttpURLConnection c = (HttpURLConnection) new URL(r.url).openConnection();
                c.setConnectTimeout(30000);
                c.setReadTimeout(60000);
                c.setRequestProperty("Accept-Encoding", "identity"); // byte ranges of the file itself
                if (have > 0) c.setRequestProperty("Range", "bytes=" + have + "-");
                int code = c.getResponseCode();
                if (have > 0 && code == 200) have = 0; // server ignored the range: start again
                else if (code != 200 && code != 206) throw new InstallException("Download failed: HTTP " + code);
                try (InputStream in = c.getInputStream(); RandomAccessFile out = new RandomAccessFile(part, "rw")) {
                    out.setLength(have);
                    out.seek(have);
                    byte[] buf = new byte[1 << 20];
                    int n;
                    long done = have;
                    while ((n = in.read(buf)) > 0) {
                        if (progress.cancelled()) throw new InstallException("Cancelled.");
                        out.write(buf, 0, n);
                        done += n;
                        progress.update(1, (double) done / r.size, Format.size(done) + " of " + Format.size(r.size));
                    }
                }
                if (part.length() >= r.size) break;
            } catch (InstallException e) {
                throw e;
            } catch (IOException e) {
                if (attempt >= RETRIES) throw e;
                try {
                    Thread.sleep(2000L << attempt);
                } catch (InterruptedException ie) {
                    throw new InstallException("Cancelled.");
                }
            }
        }
        if (!part.renameTo(zip)) throw new IOException("cannot rename " + part);
    }

    private static void verify(Catalog.Release r, File zip, Progress progress) throws IOException {
        MessageDigest sha1;
        try {
            sha1 = MessageDigest.getInstance("SHA-1");
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        long total = zip.length(), done = 0;
        try (InputStream in = new FileInputStream(zip)) {
            byte[] buf = new byte[1 << 20];
            int n;
            while ((n = in.read(buf)) > 0) {
                sha1.update(buf, 0, n);
                done += n;
                progress.update(2, (double) done / total, null);
            }
        }
        StringBuilder hex = new StringBuilder();
        for (byte b : sha1.digest()) hex.append(String.format("%02x", b));
        if (!hex.toString().equalsIgnoreCase(r.sha1)) {
            zip.delete();
            throw new InstallException("The download of " + r.describe()
                    + " was damaged on the way, so it was not installed. Try again.");
        }
    }

    private static ZipEntry find(ZipFile z, String name) {
        Enumeration<? extends ZipEntry> e = z.entries();
        while (e.hasMoreElements()) {
            ZipEntry x = e.nextElement();
            String n = x.getName();
            if (n.equals(name) || n.endsWith("/" + name)) return x;
        }
        return null;
    }

    /** Partitions unpacked besides system, to the directory of the same name. */
    private static final String[] EXTRA_PARTITIONS = { "vendor", "product", "system_ext", "odm" };

    private static void unpack(File zipFile, File root, Progress progress) throws IOException {
        try (ZipFile z = new ZipFile(zipFile)) {
            ZipEntry system = find(z, "system.img");
            if (system == null) throw new InstallException("This image has no system.img; it is not supported yet.");
            ZipEntry vendor = find(z, "vendor.img");
            ZipEntry ramdisk = find(z, "ramdisk.img");
            Step step = new Step(progress, system.getSize() + (vendor != null ? vendor.getSize() : 0));

            File tmp = new File(root.getParentFile(), "partition.img");
            boolean systemAsRoot;
            java.util.Set<String> done = new java.util.HashSet<>();
            try {
                inflate(z, system, tmp, step);
                Map<String, Long> parts = Partitions.find(tmp);
                Long sysOff = parts.containsKey("system") ? parts.get("system") : parts.get("");
                if (sysOff == null) throw new InstallException("system.img has no system partition: " + parts.keySet());
                File sys = new File(root, ".system");
                step.extract(tmp, sysOff, sys, "system");
                systemAsRoot = new File(sys, "system/build.prop").exists();
                if (systemAsRoot) {
                    // System-as-root (Android 9 and later): the partition is the whole root filesystem.
                    for (String n : sys.list()) {
                        File to = new File(root, n);
                        Files.delete(to);
                        if (!new File(sys, n).renameTo(to)) throw new IOException("cannot move " + n);
                    }
                    Files.delete(sys);
                } else if (!sys.renameTo(new File(root, "system"))) {
                    throw new IOException("cannot move system");
                }
                for (String name : EXTRA_PARTITIONS) {
                    Long off = parts.get(name);
                    if (off == null) continue;
                    extractTo(step, tmp, off, root, name);
                    done.add(name);
                }
            } finally {
                tmp.delete();
            }
            if (vendor != null && !done.contains("vendor")) {
                try {
                    inflate(z, vendor, tmp, step);
                    Map<String, Long> parts = Partitions.find(tmp);
                    Long off = parts.containsKey("vendor") ? parts.get("vendor") : parts.values().iterator().next();
                    extractTo(step, tmp, off, root, "vendor");
                } finally {
                    tmp.delete();
                }
            }
            if (ramdisk != null) {
                progress.update(3, step.fraction(), "ramdisk");
                try (InputStream in = new BufferedInputStream(z.getInputStream(ramdisk))) {
                    Cpio.extract(Compression.open(in), root, !systemAsRoot);
                }
            }
            Apex.unpackAll(root, tmp, step);
        }
    }

    private static void extractTo(Step step, File image, long offset, File root, String name) throws IOException {
        File staging = new File(root, "." + name);
        step.extract(image, offset, staging, name);
        File target = new File(root, name);
        Files.delete(target); // a mount point directory, or a symlink into /system
        if (!staging.renameTo(target)) throw new IOException("cannot move " + name);
    }

    private static void inflate(ZipFile z, ZipEntry e, File tmp, Step step) throws IOException {
        String name = e.getName().substring(e.getName().lastIndexOf('/') + 1);
        try (InputStream in = z.getInputStream(e)) {
            SparseImage.write(in, tmp, n -> step.inflating(n, name));
        }
        step.inflated(e.getSize());
    }

    /** Progress of the unpack step: inflating counts half of an image, unpacking the other half. */
    static final class Step {
        final Progress progress;
        final long total;
        long base;      // bytes of images finished
        long current;   // size of the image being unpacked

        Step(Progress progress, long total) {
            this.progress = progress;
            this.total = Math.max(1, total);
        }

        double fraction() {
            return Math.min(1, (double) base / total);
        }

        void inflating(long n, String name) {
            progress.update(3, (base + n / 2.0) / total, name);
        }

        void inflated(long size) {
            current = size;
        }

        void extract(File image, long offset, File dest, String name) throws IOException {
            if (progress.cancelled()) throw new InstallException("Cancelled.");
            final long start = base;
            final long size = current;
            Thread poll = new Thread(() -> {
                while (!Thread.currentThread().isInterrupted()) {
                    long done = Native.extractedBytes();
                    progress.update(3, Math.min(1, (start + size / 2.0 + Math.min(done, size / 2.0)) / total), name);
                    if (progress.cancelled()) Native.cancelExtract();
                    try {
                        Thread.sleep(250);
                    } catch (InterruptedException ie) {
                        return;
                    }
                }
            });
            poll.start();
            String err;
            try {
                err = Native.extractExt4(image.getPath(), offset, dest.getPath());
            } finally {
                poll.interrupt();
            }
            if (err != null) throw new InstallException("Cannot unpack " + name + ": " + err);
            base += size;
            current = 0;
        }
    }

    /** gzip or plain input. */
    static final class Compression {
        static InputStream open(InputStream in) throws IOException {
            in.mark(4);
            int a = in.read(), b = in.read();
            in.reset();
            if (a == 0x1f && b == 0x8b) return new GZIPInputStream(in, 65536);
            if (a == 0x02 && b == 0x21) return new Lz4Legacy(in);
            return in;
        }
    }
}
