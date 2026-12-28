package io.github.aaron_gh.guestdroid;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

/** Runs shell commands in the running guest through its gdshell service. */
final class GuestShell {
    private final File socket;

    GuestShell(File rootfs) {
        // Unix socket paths are limited to 107 bytes: gd-run.sh links files/gd/sock to the running guest's /dev/socket.
        File direct = new File(rootfs, "dev/socket/gdshell");
        File link = new File(rootfs.getParentFile().getParentFile().getParentFile(), "sock/gdshell");
        socket = direct.getPath().length() < 108 ? direct : link;
    }

    boolean available() {
        return socket.exists();
    }

    /** Runs one command line; returns its output (stdout and stderr), without the guest linker's warnings. */
    String run(String command) throws IOException {
        try (LocalSocket s = new LocalSocket()) {
            s.connect(new LocalSocketAddress(socket.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            s.setSoTimeout(120000);
            s.getOutputStream().write((command.replace('\n', ' ') + "\n").getBytes(StandardCharsets.UTF_8));
            s.shutdownOutput();
            InputStream in = s.getInputStream();
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            StringBuilder r = new StringBuilder();
            for (String line : out.toString("UTF-8").split("\n")) {
                if (line.contains("unused DT entry") && line.contains("0x70000001")) continue; // linker vDSO warning
                r.append(line).append('\n');
            }
            return r.toString().trim();
        }
    }
}
