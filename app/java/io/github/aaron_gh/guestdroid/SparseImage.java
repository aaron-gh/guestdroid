package io.github.aaron_gh.guestdroid;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.function.LongConsumer;

/**
 * Writes a partition image stream to a file, leaving all-zero blocks as holes. Expands Android
 * sparse images (magic 0xed26ff3a) on the way.
 */
final class SparseImage {
    private static final int BLOCK = 4096;
    private static final int MAGIC = 0xed26ff3a;

    private SparseImage() {
    }

    static void write(InputStream in, File out, LongConsumer progress) throws IOException {
        DataInputStream din = new DataInputStream(new java.io.BufferedInputStream(in, 1 << 20));
        try (RandomAccessFile f = new RandomAccessFile(out, "rw")) {
            f.setLength(0);
            din.mark(28);
            byte[] head = new byte[28];
            int got = readFully(din, head, 28);
            ByteBuffer h = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
            if (got == 28 && h.getInt(0) == MAGIC) {
                expandSparse(din, h, f, progress);
            } else {
                din.reset();
                copyRaw(din, f, progress);
            }
        }
    }

    private static void copyRaw(InputStream in, RandomAccessFile f, LongConsumer progress) throws IOException {
        byte[] buf = new byte[BLOCK];
        long pos = 0;
        int n;
        while ((n = readFully(in, buf, BLOCK)) > 0) {
            if (!zero(buf, n)) {
                f.seek(pos);
                f.write(buf, 0, n);
            }
            pos += n;
            if ((pos & ((1 << 24) - 1)) == 0) progress.accept(pos);
            if (n < BLOCK) break;
        }
        f.setLength(pos);
        progress.accept(pos);
    }

    private static void expandSparse(DataInputStream in, ByteBuffer h, RandomAccessFile f, LongConsumer progress)
            throws IOException {
        int fileHdr = h.getShort(8) & 0xffff;
        int chunkHdr = h.getShort(10) & 0xffff;
        int blkSz = h.getInt(12);
        long totalBlks = h.getInt(16) & 0xffffffffL;
        int chunks = h.getInt(20);
        skip(in, fileHdr - 28);
        byte[] ch = new byte[chunkHdr];
        byte[] buf = new byte[blkSz];
        long blk = 0;
        long read = fileHdr;
        for (int i = 0; i < chunks; i++) {
            readFully(in, ch, chunkHdr);
            ByteBuffer c = ByteBuffer.wrap(ch).order(ByteOrder.LITTLE_ENDIAN);
            int type = c.getShort(0) & 0xffff;
            long count = c.getInt(4) & 0xffffffffL;
            long size = c.getInt(8) & 0xffffffffL;
            skip(in, 0);
            switch (type) {
                case 0xcac1: // raw
                    for (long b = 0; b < count; b++) {
                        readFully(in, buf, blkSz);
                        if (!zero(buf, blkSz)) {
                            f.seek((blk + b) * blkSz);
                            f.write(buf);
                        }
                    }
                    break;
                case 0xcac2: { // fill
                    byte[] v = new byte[4];
                    readFully(in, v, 4);
                    if (v[0] != 0 || v[1] != 0 || v[2] != 0 || v[3] != 0) {
                        for (int k = 0; k < blkSz; k++) buf[k] = v[k & 3];
                        for (long b = 0; b < count; b++) {
                            f.seek((blk + b) * blkSz);
                            f.write(buf);
                        }
                    }
                    break;
                }
                case 0xcac3: // don't care
                    break;
                case 0xcac4: // CRC32
                    skip(in, 4);
                    break;
                default:
                    throw new IOException("Bad sparse chunk type " + Integer.toHexString(type));
            }
            if (type != 0xcac4) blk += count;
            read += size;
            progress.accept(read);
        }
        f.setLength(totalBlks * blkSz);
    }

    private static boolean zero(byte[] b, int n) {
        for (int i = 0; i < n; i++) if (b[i] != 0) return false;
        return true;
    }

    private static int readFully(InputStream in, byte[] b, int n) throws IOException {
        int off = 0;
        while (off < n) {
            int r = in.read(b, off, n - off);
            if (r < 0) break;
            off += r;
        }
        return off;
    }

    private static void skip(InputStream in, long n) throws IOException {
        while (n > 0) {
            long s = in.skip(n);
            if (s <= 0) {
                if (in.read() < 0) throw new IOException("Truncated image");
                s = 1;
            }
            n -= s;
        }
    }
}
