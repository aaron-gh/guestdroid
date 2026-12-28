package io.github.aaron_gh.guestdroid;

import java.util.Locale;

/** Text formats. */
final class Format {
    private Format() {
    }

    static String size(long bytes) {
        if (bytes >= 1L << 30) return String.format(Locale.ROOT, "%.1f GB", bytes / (double) (1L << 30));
        if (bytes >= 1L << 20) return String.format(Locale.ROOT, "%d MB", bytes >> 20);
        return String.format(Locale.ROOT, "%d KB", Math.max(1, bytes >> 10));
    }
}
