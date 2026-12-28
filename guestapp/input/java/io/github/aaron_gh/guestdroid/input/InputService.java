package io.github.aaron_gh.guestdroid.input;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.inputmethodservice.InputMethodService;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.util.Base64;
import android.util.Log;
import android.view.KeyEvent;
import android.view.View;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * The guest's input method, connected to GuestDroid on the host through /dev/gdinput (lines of
 * text). Guest to host: "show INPUTTYPE IMEOPTIONS", "hide", "clip BASE64". Host to guest:
 * "commit BASE64 POS", "compose BASE64 POS", "finish", "delete BEFORE AFTER",
 * "key ACTION KEYCODE META", "action ID", "clip BASE64". It shows no keyboard of its own.
 */
public class InputService extends InputMethodService {
    private static final String TAG = "GuestDroidInput";
    private static final String SOCKET = "/dev/gdinput";

    private final Handler main = new Handler(Looper.getMainLooper());
    private final Object lock = new Object();
    private OutputStream out;
    private volatile boolean running = true;
    private ClipboardManager clipboard;
    private String lastClip;
    private String shown; // the last "show" line, sent again after a reconnection

    private final ClipboardManager.OnPrimaryClipChangedListener clipListener = () -> {
        String text = clipText();
        if (text != null && !text.equals(lastClip)) {
            lastClip = text;
            Log.i(TAG, "clipboard to the host: " + text.length() + " characters");
            send("clip " + b64(text));
        }
    };

    private int rotation = -1;

    /** Sends the default display's rotation if it changed (or always, when FORCE). */
    private void sendRotation(boolean force) {
        android.view.Display d = getSystemService(android.hardware.display.DisplayManager.class).getDisplay(android.view.Display.DEFAULT_DISPLAY);
        int r = d != null ? d.getRotation() : 0;
        if (force || r != rotation) {
            rotation = r;
            send("rotation " + r);
        }
    }

    private final android.hardware.display.DisplayManager.DisplayListener displayListener =
            new android.hardware.display.DisplayManager.DisplayListener() {
                @Override
                public void onDisplayAdded(int displayId) {
                }

                @Override
                public void onDisplayRemoved(int displayId) {
                }

                @Override
                public void onDisplayChanged(int displayId) {
                    if (displayId != android.view.Display.DEFAULT_DISPLAY) return;
                    // The rotation may change after the first event of a change.
                    sendRotation(false);
                    main.postDelayed(() -> sendRotation(false), 300);
                    main.postDelayed(() -> sendRotation(false), 1000);
                }
            };

    @Override
    public void onCreate() {
        super.onCreate();
        getSystemService(android.hardware.display.DisplayManager.class).registerDisplayListener(displayListener, main);
        clipboard = getSystemService(ClipboardManager.class);
        if (clipboard != null) clipboard.addPrimaryClipChangedListener(clipListener);
        new Thread(this::connectLoop, "GuestDroidInput").start();
    }

    @Override
    public void onDestroy() {
        running = false;
        if (clipboard != null) clipboard.removePrimaryClipChangedListener(clipListener);
        super.onDestroy();
    }

    // ---- shown as a keyboard (of no height): the host's keyboard is the one used ----

    @Override
    public boolean onEvaluateInputViewShown() {
        return true;
    }

    @Override
    public boolean onShowInputRequested(int flags, boolean configChange) {
        return true;
    }

    @Override
    public boolean onEvaluateFullscreenMode() {
        return false;
    }

    @Override
    public View onCreateInputView() {
        return new View(this) {
            @Override
            protected void onMeasure(int w, int h) {
                setMeasuredDimension(0, 0);
            }
        };
    }

    /** The app keeps the whole screen and every touch. */
    @Override
    public void onComputeInsets(Insets outInsets) {
        super.onComputeInsets(outInsets);
        View decor = getWindow().getWindow().getDecorView();
        outInsets.contentTopInsets = decor.getHeight();
        outInsets.visibleTopInsets = decor.getHeight();
        outInsets.touchableInsets = Insets.TOUCHABLE_INSETS_REGION;
        outInsets.touchableRegion.setEmpty();
    }

    @Override
    public void onStartInputView(EditorInfo info, boolean restarting) {
        super.onStartInputView(info, restarting);
        shown = "show " + info.inputType + " " + info.imeOptions;
        send(shown);
    }

    @Override
    public void onFinishInputView(boolean finishingInput) {
        super.onFinishInputView(finishingInput);
        shown = null;
        send("hide");
    }

    // ---- connection ----

    private void connectLoop() {
        while (running) {
            try (LocalSocket s = new LocalSocket()) {
                s.connect(new LocalSocketAddress(SOCKET, LocalSocketAddress.Namespace.FILESYSTEM));
                synchronized (lock) {
                    out = s.getOutputStream();
                }
                Log.i(TAG, "connected to the host");
                send("ime");
                main.post(() -> sendRotation(true));
                String clip = clipText();
                if (clip != null) {
                    lastClip = clip;
                    send("clip " + b64(clip));
                }
                String sh = shown;
                if (sh != null) send(sh);
                BufferedReader in = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
                String line;
                while ((line = in.readLine()) != null) {
                    final String l = line;
                    main.post(() -> handle(l));
                }
            } catch (IOException e) {
                // the host is not listening yet, or went away
            }
            synchronized (lock) {
                out = null;
            }
            try {
                Thread.sleep(2000);
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    private void send(String line) {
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

    private void handle(String line) {
        String[] a = line.split(" ");
        InputConnection ic = getCurrentInputConnection();
        try {
            switch (a[0]) {
                case "commit":
                    if (ic != null) ic.commitText(unb64(a[1]), Integer.parseInt(a[2]));
                    break;
                case "compose":
                    if (ic != null) ic.setComposingText(unb64(a[1]), Integer.parseInt(a[2]));
                    break;
                case "finish":
                    if (ic != null) ic.finishComposingText();
                    break;
                case "delete":
                    if (ic != null) ic.deleteSurroundingText(Integer.parseInt(a[1]), Integer.parseInt(a[2]));
                    break;
                case "key":
                    if (ic != null) {
                        long now = android.os.SystemClock.uptimeMillis();
                        ic.sendKeyEvent(new KeyEvent(now, now, Integer.parseInt(a[1]), Integer.parseInt(a[2]), 0,
                                Integer.parseInt(a[3]), -1, 0, KeyEvent.FLAG_SOFT_KEYBOARD | KeyEvent.FLAG_KEEP_TOUCH_MODE));
                    }
                    break;
                case "action":
                    if (ic != null) ic.performEditorAction(Integer.parseInt(a[1]));
                    break;
                case "clip": {
                    String text = a.length > 1 ? unb64(a[1]) : "";
                    if (clipboard != null && !text.equals(lastClip)) {
                        lastClip = text;
                        clipboard.setPrimaryClip(ClipData.newPlainText("Host", text));
                        Log.i(TAG, "clipboard from the host: " + text.length() + " characters");
                    }
                    break;
                }
                default:
                    break;
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "command " + a[0] + ": " + e);
        }
    }

    private String clipText() {
        try {
            ClipData c = clipboard != null ? clipboard.getPrimaryClip() : null;
            if (c == null || c.getItemCount() == 0) return null;
            CharSequence t = c.getItemAt(0).coerceToText(this);
            return t != null ? t.toString() : null;
        } catch (RuntimeException e) {
            return null;
        }
    }

    private static String b64(String s) {
        return Base64.encodeToString(s.getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP);
    }

    private static String unb64(String s) {
        return new String(Base64.decode(s, Base64.NO_WRAP), StandardCharsets.UTF_8);
    }
}
