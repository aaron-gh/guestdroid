package io.github.aaron_gh.guestdroid;

import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.util.Base64;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * The connection to the guest's input method (guestapp/input) through files/gd/input, bound in
 * the guest as /dev/gdinput. See InputService there for the lines exchanged.
 */
final class InputBridge {
    private static final String TAG = "GuestDroid";

    interface Listener {
        /** The guest wants text input (inputType, imeOptions), or not (show false). */
        void onGuestInput(boolean show, int inputType, int imeOptions);

        /** The guest's clipboard changed. */
        void onGuestClip(String text);

        /** The guest display's rotation (Surface.ROTATION_*). */
        void onGuestRotation(int rotation);
    }

    private static final CopyOnWriteArrayList<Listener> listeners = new CopyOnWriteArrayList<>();
    private static final Handler main = new Handler(Looper.getMainLooper());
    private static final Object lock = new Object();
    private static OutputStream out;
    private static LocalSocket server;
    private static Thread thread;
    private static volatile boolean shown;
    private static volatile int inputType, imeOptions;
    private static volatile int rotation;

    static int rotation() {
        return rotation;
    }

    private InputBridge() {
    }

    static File socketFile(File home) {
        return new File(home, "input");
    }

    static void addListener(Listener l) {
        listeners.add(l);
    }

    static void removeListener(Listener l) {
        listeners.remove(l);
    }

    static boolean shown() {
        return shown;
    }

    static int inputType() {
        return inputType;
    }

    static int imeOptions() {
        return imeOptions;
    }

    /** Listens for the guest input method (one connection at a time). */
    static synchronized void start(android.content.Context context, File home) {
        appContext = context.getApplicationContext();
        if (thread != null) return;
        File f = socketFile(home);
        LocalServerSocket ss;
        try {
            f.delete();
            LocalSocket s = new LocalSocket();
            s.bind(new LocalSocketAddress(f.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            f.setReadable(true, false);
            f.setWritable(true, false);
            server = s;
            ss = new LocalServerSocket(s.getFileDescriptor());
        } catch (IOException e) {
            Log.w(TAG, "Input socket: " + e);
            return;
        }
        thread = new Thread(() -> serve(ss), "GuestInput");
        thread.start();
    }

    private static void serve(LocalServerSocket ss) {
        while (true) {
            LocalSocket c;
            try {
                c = ss.accept();
            } catch (IOException e) {
                Log.w(TAG, "Guest input socket: " + e);
                return;
            }
            new Thread(() -> client(c), "GuestInputClient").start();
        }
    }

    /** One guest connection: the input method (first line "ime") or a vibrator HAL. */
    private static void client(LocalSocket c) {
        OutputStream mine = null;
        try (LocalSocket s = c) {
            BufferedReader in = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
            String line;
            while ((line = in.readLine()) != null) {
                if (line.equals("ime")) {
                    mine = s.getOutputStream();
                    synchronized (lock) {
                        out = mine;
                    }
                } else {
                    handle(line);
                }
            }
        } catch (IOException e) {
            Log.w(TAG, "Guest input connection: " + e);
        }
        if (mine != null) {
            synchronized (lock) {
                if (out == mine) out = null;
            }
            setShown(false, 0, 0);
        }
    }

    private static void handle(String line) {
        String[] a = line.split(" ");
        try {
            if (a[0].equals("show") && a.length >= 3) {
                setShown(true, Integer.parseInt(a[1]), Integer.parseInt(a[2]));
            } else if (a[0].equals("hide")) {
                setShown(false, 0, 0);
            } else if (a[0].equals("rotation") && a.length >= 2) {
                int r = Integer.parseInt(a[1]);
                Log.i(TAG, "Guest display rotation " + r);
                rotation = r;
                main.post(() -> {
                    for (Listener l : listeners) l.onGuestRotation(r);
                });
            } else if (a[0].equals("vibrate") && a.length >= 2) {
                vibrate(Long.parseLong(a[1]));
            } else if (a[0].equals("clip")) {
                String text = a.length > 1 ? unb64(a[1]) : "";
                main.post(() -> {
                    for (Listener l : listeners) l.onGuestClip(text);
                });
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "Guest input line: " + e);
        }
    }

    static android.content.Context appContext;

    /** A guest vibration of MS milliseconds on the host's vibrator; 0 ends it. */
    private static void vibrate(long ms) {
        android.content.Context c = appContext;
        if (c == null) return;
        android.os.Vibrator v = c.getSystemService(android.os.VibratorManager.class).getDefaultVibrator();
        if (ms <= 0) {
            v.cancel();
        } else {
            v.vibrate(android.os.VibrationEffect.createOneShot(Math.min(ms, 10000), android.os.VibrationEffect.DEFAULT_AMPLITUDE));
        }
    }

    private static void setShown(boolean s, int type, int options) {
        Log.i(TAG, "Guest text input " + (s ? "shown, type " + Integer.toHexString(type) : "hidden"));
        shown = s;
        inputType = type;
        imeOptions = options;
        main.post(() -> {
            for (Listener l : listeners) l.onGuestInput(s, type, options);
        });
    }

    private static void send(String line) {
        synchronized (lock) {
            if (out == null) return;
            try {
                out.write((line + "\n").getBytes(StandardCharsets.UTF_8));
                out.flush();
            } catch (IOException e) {
                out = null;
            }
        }
    }

    static void commit(CharSequence text, int pos) {
        send("commit " + b64(text.toString()) + " " + pos);
    }

    static void compose(CharSequence text, int pos) {
        send("compose " + b64(text.toString()) + " " + pos);
    }

    static void finishComposing() {
        send("finish");
    }

    static void delete(int before, int after) {
        send("delete " + before + " " + after);
    }

    static void key(int action, int keyCode, int meta) {
        send("key " + action + " " + keyCode + " " + meta);
    }

    static void editorAction(int id) {
        send("action " + id);
    }

    static void clip(String text) {
        send("clip " + b64(text));
    }

    private static String b64(String s) {
        return Base64.encodeToString(s.getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP);
    }

    private static String unb64(String s) {
        return new String(Base64.decode(s, Base64.NO_WRAP), StandardCharsets.UTF_8);
    }
}
