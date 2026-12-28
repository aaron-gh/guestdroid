package io.github.aaron_gh.guestdroid;

import android.system.ErrnoException;
import android.system.Os;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * APEX modules (Android 10 and later). apexd would mount each module's payload at
 * /apex/<name>; with no mounts available, payloads are unpacked there at install time.
 * Flattened modules (directories) move there. /apex/apex-info-list.xml lists them as apexd does.
 */
final class Apex {
    private static final String[] DIRS = { "system/apex", "system_ext/apex", "product/apex", "vendor/apex" };

    private Apex() {
    }

    static void unpackAll(File root, File tmp, Installer.Step step) throws IOException {
        File apex = new File(root, "apex");
        StringBuilder list = new StringBuilder("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<apex-info-list>\n");
        boolean any = false;
        for (String dir : DIRS) {
            File d = inRoot(root, dir);
            if (d == null) continue;
            String[] names = d.list();
            if (names == null) continue;
            java.util.Arrays.sort(names);
            for (String n : names) {
                File f = new File(d, n);
                String guestPath = "/" + dir + "/" + n;
                String[] info; // name, version
                if (f.isDirectory() && !java.nio.file.Files.isSymbolicLink(f.toPath())) {
                    info = manifest(new File(f, "apex_manifest.pb"), new File(f, "apex_manifest.json"));
                    if (info == null) continue;
                    apex.mkdirs();
                    // apexd bind-mounts a flattened module at /apex/<name>, and the linker allows
                    // libraries only there: the directory moves, its old path becomes a symlink.
                    File target = new File(apex, info[0]);
                    if (target.exists() || java.nio.file.Files.isSymbolicLink(target.toPath())) continue;
                    if (!f.renameTo(target)) throw new IOException("cannot move " + guestPath);
                    try {
                        Os.symlink("/apex/" + info[0], f.getPath());
                    } catch (ErrnoException e) {
                        throw new IOException(e);
                    }
                } else if (n.endsWith(".apex") || n.endsWith(".capex")) {
                    step.progress.update(3, step.fraction(), n);
                    try {
                        info = unpackModule(f, apex, tmp);
                    } catch (Installer.InstallException e) {
                        throw new Installer.InstallException(guestPath + ": " + e.getMessage());
                    }
                    if (info == null) continue;
                    sharedLibs(apex, info[0]);
                } else {
                    continue;
                }
                link(apex, info[0] + "@" + info[1], info[0]);
                list.append("    <apex-info moduleName=\"").append(info[0]).append("\" modulePath=\"").append(guestPath)
                        .append("\" preinstalledModulePath=\"").append(guestPath).append("\" versionCode=\"").append(info[1])
                        .append("\" versionName=\"\" isFactory=\"true\" isActive=\"true\" lastUpdateMillis=\"0\"/>\n");
                any = true;
            }
        }
        if (!any) return;
        list.append("</apex-info-list>\n");
        try (OutputStream out = new FileOutputStream(new File(apex, "apex-info-list.xml"))) {
            out.write(list.toString().getBytes(StandardCharsets.UTF_8));
        }
    }

    /**
     * Unpacks one module; returns {name, version} or null. Compressed modules (original_apex
     * inside) are .capex files, or .apex files in Google's release images.
     */
    private static String[] unpackModule(File file, File apex, File tmp) throws IOException {
        File inner = null;
        try {
            File module = file;
            try (ZipFile z = new ZipFile(file)) {
                ZipEntry e = z.getEntry("original_apex");
                if (e != null && z.getEntry("apex_payload.img") == null) {
                    inner = new File(tmp.getPath() + ".apex");
                    copy(z.getInputStream(e), inner);
                    module = inner;
                }
            }
            try (ZipFile z = new ZipFile(module)) {
                String[] info = null;
                ZipEntry m = z.getEntry("apex_manifest.pb");
                if (m != null) info = parsePb(read(z.getInputStream(m)));
                if (info == null && (m = z.getEntry("apex_manifest.json")) != null) info = parseJson(new String(read(z.getInputStream(m)), StandardCharsets.UTF_8));
                ZipEntry payload = z.getEntry("apex_payload.img");
                if (info == null || payload == null) return null;
                try (InputStream in = z.getInputStream(payload)) {
                    SparseImage.write(in, tmp, n -> { });
                }
                File dest = new File(apex, info[0]);
                Files.delete(dest);
                String err = Native.extractExt4(tmp.getPath(), 0, dest.getPath());
                if (err != null) throw new Installer.InstallException("Cannot unpack " + file.getName() + ": " + err);
                return info;
            }
        } finally {
            tmp.delete();
            if (inner != null) inner.delete();
        }
    }

    /**
     * A module that provides shared libraries to others (Google's mainline primary libs: lib64/<lib>/<hash>/<lib>),
     * which apexd mounts at /apex/sharedlibs, where the other modules' library symlinks point.
     */
    private static void sharedLibs(File apex, String name) throws IOException {
        File dir = new File(apex, name), lib64 = new File(dir, "lib64");
        String[] libs = lib64.list();
        if (libs == null || libs.length == 0) return;
        for (String l : libs) if (!l.endsWith(".so") || !new File(lib64, l).isDirectory()) return;
        File shared = new File(apex, "sharedlibs");
        if (shared.exists()) return;
        if (!dir.renameTo(shared)) throw new IOException("cannot move /apex/" + name);
        try {
            Os.symlink("sharedlibs", dir.getPath());
        } catch (ErrnoException e) {
            throw new IOException(e);
        }
    }

    /**
     * ROOT/REL with symbolic links resolved inside ROOT (as the guest sees them: Android 10's
     * /product is a link to /system/product, which on the host would be the host's own), or null
     * when it does not exist.
     */
    static File inRoot(File root, String rel) {
        java.util.ArrayDeque<String> todo = new java.util.ArrayDeque<>(java.util.Arrays.asList(rel.split("/")));
        java.util.ArrayList<String> done = new java.util.ArrayList<>();
        for (int links = 0; !todo.isEmpty(); ) {
            String c = todo.pollFirst();
            if (c.isEmpty() || c.equals(".")) continue;
            if (c.equals("..")) {
                if (!done.isEmpty()) done.remove(done.size() - 1);
                continue;
            }
            File f = new File(root, String.join("/", done) + "/" + c);
            if (java.nio.file.Files.isSymbolicLink(f.toPath())) {
                if (++links > 16) return null;
                String target;
                try {
                    target = java.nio.file.Files.readSymbolicLink(f.toPath()).toString();
                } catch (IOException e) {
                    return null;
                }
                if (target.startsWith("/")) done.clear();
                java.util.List<String> parts = java.util.Arrays.asList(target.split("/"));
                for (int i = parts.size() - 1; i >= 0; i--) todo.addFirst(parts.get(i));
                continue;
            }
            done.add(c);
        }
        File f = new File(root, String.join("/", done));
        return f.exists() ? f : null;
    }

    private static String[] manifest(File pb, File json) throws IOException {
        if (pb.exists()) return parsePb(java.nio.file.Files.readAllBytes(pb.toPath()));
        if (json.exists()) return parseJson(new String(java.nio.file.Files.readAllBytes(json.toPath()), StandardCharsets.UTF_8));
        return null;
    }

    /** ApexManifest protobuf: field 1 name (string), field 2 version (varint). */
    static String[] parsePb(byte[] b) {
        String name = null;
        long version = 0;
        int i = 0;
        while (i < b.length) {
            long[] key = varint(b, i);
            i = (int) key[1];
            int field = (int) (key[0] >>> 3), type = (int) (key[0] & 7);
            if (type == 0) {
                long[] v = varint(b, i);
                i = (int) v[1];
                if (field == 2) version = v[0];
            } else if (type == 2) {
                long[] len = varint(b, i);
                i = (int) len[1];
                if (field == 1) name = new String(b, i, (int) len[0], StandardCharsets.UTF_8);
                i += (int) len[0];
            } else if (type == 5) {
                i += 4;
            } else if (type == 1) {
                i += 8;
            } else {
                break;
            }
        }
        return name == null ? null : new String[] { name, Long.toString(version) };
    }

    private static long[] varint(byte[] b, int i) {
        long v = 0;
        int shift = 0;
        while (i < b.length) {
            int x = b[i++] & 0xff;
            v |= (long) (x & 0x7f) << shift;
            if (x < 0x80) break;
            shift += 7;
        }
        return new long[] { v, i };
    }

    static String[] parseJson(String s) {
        java.util.regex.Matcher n = java.util.regex.Pattern.compile("\"name\"\\s*:\\s*\"([^\"]+)\"").matcher(s);
        java.util.regex.Matcher v = java.util.regex.Pattern.compile("\"version\"\\s*:\\s*(\\d+)").matcher(s);
        if (!n.find()) return null;
        return new String[] { n.group(1), v.find() ? v.group(1) : "0" };
    }

    private static void link(File dir, String name, String target) throws IOException {
        File l = new File(dir, name);
        Files.delete(l);
        try {
            Os.symlink(target, l.getPath());
        } catch (ErrnoException e) {
            throw new IOException(l + ": " + e.getMessage(), e);
        }
    }

    private static byte[] read(InputStream in) throws IOException {
        try (InputStream i = in) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = i.read(buf)) > 0) out.write(buf, 0, n);
            return out.toByteArray();
        }
    }

    private static void copy(InputStream in, File to) throws IOException {
        try (InputStream i = in; OutputStream out = new FileOutputStream(to)) {
            byte[] buf = new byte[1 << 20];
            int n;
            while ((n = i.read(buf)) > 0) out.write(buf, 0, n);
        }
    }
}
