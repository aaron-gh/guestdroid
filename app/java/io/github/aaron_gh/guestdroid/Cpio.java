package io.github.aaron_gh.guestdroid;

import android.system.ErrnoException;
import android.system.Os;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

/** Extracts a newc cpio archive (Android ramdisks), with owners in the user.gd.owner xattr. */
final class Cpio {
    private Cpio() {
    }

    /**
     * rootIsRamdisk: the ramdisk is the guest's root filesystem (Android 9 and earlier without
     * system-as-root). Otherwise it goes to .gd/ramdisk for reference only.
     */
    static void extract(InputStream in, File root, boolean rootIsRamdisk) throws IOException {
        File dest = rootIsRamdisk ? root : new File(root, ".gd/ramdisk");
        dest.mkdirs();
        byte[] hdr = new byte[110];
        long pos = 0;
        while (true) {
            if (read(in, hdr, 110) < 110) break;
            pos += 110;
            String magic = new String(hdr, 0, 6, StandardCharsets.US_ASCII);
            if (!magic.equals("070701") && !magic.equals("070702")) throw new IOException("Bad cpio header");
            int mode = hex(hdr, 14), uid = hex(hdr, 22), gid = hex(hdr, 30);
            long size = hex(hdr, 54) & 0xffffffffL;
            int nameSize = hex(hdr, 94);
            byte[] nb = new byte[nameSize];
            read(in, nb, nameSize);
            pos += nameSize;
            pos = pad(in, pos);
            String name = new String(nb, 0, Math.max(0, nameSize - 1), StandardCharsets.UTF_8);
            if (name.equals("TRAILER!!!")) break;
            byte[] data = new byte[(int) size];
            read(in, data, (int) size);
            pos += size;
            pos = pad(in, pos);
            if (name.equals(".") || name.contains("..")) continue;
            File f = new File(dest, name);
            int type = mode & 0170000;
            try {
                if (type == 0040000) {
                    f.mkdirs();
                } else if (type == 0100000) {
                    f.getParentFile().mkdirs();
                    try (FileOutputStream out = new FileOutputStream(f)) {
                        out.write(data);
                    }
                } else if (type == 0120000) {
                    f.getParentFile().mkdirs();
                    Files.delete(f);
                    Os.symlink(new String(data, StandardCharsets.UTF_8), f.getPath());
                    continue;
                } else {
                    continue; // device nodes are provided by gd-run.sh
                }
                Os.chmod(f.getPath(), mode & 07777 | (type == 0040000 ? 0700 : 0600));
                Os.setxattr(f.getPath(), "user.gd.owner", (uid + ":" + gid).getBytes(StandardCharsets.US_ASCII), 0);
            } catch (ErrnoException e) {
                throw new IOException(name + ": " + e.getMessage(), e);
            }
        }
    }

    private static int hex(byte[] b, int off) {
        return (int) Long.parseLong(new String(b, off, 8, StandardCharsets.US_ASCII), 16);
    }

    private static long pad(InputStream in, long pos) throws IOException {
        while ((pos & 3) != 0) {
            if (in.read() < 0) break;
            pos++;
        }
        return pos;
    }

    private static int read(InputStream in, byte[] b, int n) throws IOException {
        int off = 0;
        while (off < n) {
            int r = in.read(b, off, n - off);
            if (r < 0) break;
            off += r;
        }
        return off;
    }
}
