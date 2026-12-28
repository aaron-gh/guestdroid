package io.github.aaron_gh.guestdroid;

import java.io.IOException;
import java.io.InputStream;

/** LZ4 legacy frame decoder (magic 0x184c2102), as used by some Android ramdisks. */
final class Lz4Legacy extends InputStream {
    private static final int MAGIC = 0x184c2102;
    private final InputStream in;
    private byte[] out = new byte[8 << 20];
    private int outLen, outPos;
    private boolean started;

    Lz4Legacy(InputStream in) {
        this.in = in;
    }

    private int readInt() throws IOException {
        int a = in.read(), b = in.read(), c = in.read(), d = in.read();
        if (d < 0) return -1;
        return a | b << 8 | c << 16 | d << 24;
    }

    private boolean fill() throws IOException {
        if (!started) {
            if (readInt() != MAGIC) throw new IOException("Not an LZ4 legacy stream");
            started = true;
        }
        int size = readInt();
        while (size == MAGIC) size = readInt(); // concatenated frames
        if (size <= 0) return false;
        byte[] src = new byte[size];
        int off = 0;
        while (off < size) {
            int r = in.read(src, off, size - off);
            if (r < 0) throw new IOException("Truncated LZ4 block");
            off += r;
        }
        outLen = decompress(src, out);
        outPos = 0;
        return outLen > 0;
    }

    static int decompress(byte[] src, byte[] dst) throws IOException {
        int s = 0, d = 0;
        while (s < src.length) {
            int token = src[s++] & 0xff;
            int lit = token >>> 4;
            if (lit == 15) {
                int b;
                do { b = src[s++] & 0xff; lit += b; } while (b == 255);
            }
            System.arraycopy(src, s, dst, d, lit);
            s += lit;
            d += lit;
            if (s >= src.length) break;
            int offset = (src[s] & 0xff) | (src[s + 1] & 0xff) << 8;
            s += 2;
            if (offset == 0 || offset > d) throw new IOException("Bad LZ4 offset");
            int len = token & 15;
            if (len == 15) {
                int b;
                do { b = src[s++] & 0xff; len += b; } while (b == 255);
            }
            len += 4;
            for (int i = 0; i < len; i++, d++) dst[d] = dst[d - offset];
        }
        return d;
    }

    @Override
    public int read() throws IOException {
        if (outPos >= outLen && !fill()) return -1;
        return out[outPos++] & 0xff;
    }

    @Override
    public int read(byte[] b, int off, int len) throws IOException {
        if (outPos >= outLen && !fill()) return -1;
        int n = Math.min(len, outLen - outPos);
        System.arraycopy(out, outPos, b, off, n);
        outPos += n;
        return n;
    }
}
