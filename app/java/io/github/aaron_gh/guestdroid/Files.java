package io.github.aaron_gh.guestdroid;

import java.io.File;

/** File helpers. */
final class Files {
    private Files() {
    }

    /** Deletes a file or directory tree, without following symbolic links. */
    static void delete(File f) {
        if (java.nio.file.Files.isSymbolicLink(f.toPath())) {
            f.delete();
            return;
        }
        File[] children = f.listFiles();
        if (children != null) {
            f.setWritable(true);
            for (File c : children) delete(c);
        }
        f.delete();
    }

    static long size(File f) {
        if (java.nio.file.Files.isSymbolicLink(f.toPath())) return 0;
        File[] children = f.listFiles();
        if (children == null) return f.length();
        long n = 0;
        for (File c : children) n += size(c);
        return n;
    }
}
