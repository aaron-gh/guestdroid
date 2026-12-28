package io.github.aaron_gh.guestdroid;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Finds filesystems inside a disk image: a bare filesystem, GPT partitions (Android 8.0 and
 * later) and logical partitions in a super partition (dynamic partitions, Android 10 and later;
 * linear extents only, as in the emulator images).
 */
final class Partitions {
    private Partitions() {
    }

    /** Partition name to byte offset of its filesystem. A bare image maps "" to 0. */
    static Map<String, Long> find(File image) throws IOException {
        Map<String, Long> out = new LinkedHashMap<>();
        try (RandomAccessFile f = new RandomAccessFile(image, "r")) {
            if (isSuper(f, 0)) {
                readSuper(f, 0, out);
                return out;
            }
            byte[] sig = new byte[8];
            f.seek(512);
            f.readFully(sig);
            if (!"EFI PART".equals(new String(sig, StandardCharsets.US_ASCII))) {
                out.put("", 0L);
                return out;
            }
            ByteBuffer h = read(f, 512, 92);
            long entriesLba = h.getLong(72);
            int count = h.getInt(80), size = h.getInt(84);
            for (int i = 0; i < count; i++) {
                ByteBuffer e = read(f, entriesLba * 512 + (long) i * size, Math.min(size, 128));
                long first = e.getLong(32);
                if (first == 0) continue;
                byte[] nameBytes = new byte[72];
                e.position(56);
                e.get(nameBytes);
                String name = new String(nameBytes, StandardCharsets.UTF_16LE);
                int nul = name.indexOf('\0');
                if (nul >= 0) name = name.substring(0, nul);
                long offset = first * 512;
                if (isSuper(f, offset)) readSuper(f, offset, out);
                else out.put(name, offset);
            }
        }
        return out;
    }

    private static ByteBuffer read(RandomAccessFile f, long off, int len) throws IOException {
        byte[] b = new byte[len];
        f.seek(off);
        f.readFully(b);
        return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN);
    }

    /** LpMetadataGeometry ("gDla") 4096 bytes into the partition. */
    private static boolean isSuper(RandomAccessFile f, long base) throws IOException {
        if (f.length() < base + 8192) return false;
        return read(f, base + 4096, 4).getInt(0) == 0x616c4467;
    }

    private static void readSuper(RandomAccessFile f, long base, Map<String, Long> out) throws IOException {
        // Primary metadata: after the reserved 4096 bytes and two geometry copies.
        long meta = base + 4096 + 4096 * 2;
        ByteBuffer h = read(f, meta, 128);
        if (h.getInt(0) != 0x414c5030) throw new IOException("Bad super partition metadata");
        int headerSize = h.getInt(8);
        // Table descriptors: partitions, extents, groups, block devices (offset, count, size).
        int pOff = h.getInt(80), pNum = h.getInt(84), pSize = h.getInt(88);
        int eOff = h.getInt(92), eNum = h.getInt(96), eSize = h.getInt(100);
        long tables = meta + headerSize;
        long[][] extents = new long[eNum][];
        for (int i = 0; i < eNum; i++) {
            ByteBuffer e = read(f, tables + eOff + (long) i * eSize, 24);
            extents[i] = new long[] { e.getLong(0), e.getInt(8), e.getLong(12) };
        }
        for (int i = 0; i < pNum; i++) {
            ByteBuffer p = read(f, tables + pOff + (long) i * pSize, 52);
            byte[] nb = new byte[36];
            p.get(nb);
            String name = new String(nb, StandardCharsets.US_ASCII);
            int nul = name.indexOf('\0');
            if (nul >= 0) name = name.substring(0, nul);
            int firstExtent = p.getInt(40), numExtents = p.getInt(44);
            if (numExtents < 1 || firstExtent >= eNum) continue;
            long[] x = extents[firstExtent];
            if (x[1] != 0) continue; // not linear
            // Partitions of an A/B pair end in _a/_b; emulator images have neither.
            out.put(name.replaceAll("_a$", ""), base + x[2] * 512);
        }
    }
}
