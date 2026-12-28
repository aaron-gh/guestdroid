package io.github.aaron_gh.guestdroid;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;

import java.io.IOException;
import java.util.concurrent.CopyOnWriteArrayList;

/** Downloads and unpacks an Android version in the foreground, with progress. */
public class InstallService extends Service {
    static final String ACTION_INSTALL = "io.github.aaron_gh.guestdroid.action.INSTALL";
    static final String ACTION_CANCEL = "io.github.aaron_gh.guestdroid.action.CANCEL";
    private static final String TAG = "GuestDroid";
    private static final String CHANNEL = "install";
    private static final String[] STEPS = { "Downloading", "Checking", "Unpacking", "Installing the graphics renderer" };

    interface Listener {
        void onInstallProgress(String text, int permille, boolean running);
    }

    private static final CopyOnWriteArrayList<Listener> listeners = new CopyOnWriteArrayList<>();
    private static final Handler main = new Handler(Looper.getMainLooper());
    private static volatile String text = "";
    private static volatile int permille;
    private static volatile boolean running, cancelled;
    private static volatile Catalog.Release pending;
    private static volatile Catalog.Release pendingRenderer;

    private NotificationManager nm;
    private long lastNotify;

    static void addListener(Listener l) {
        listeners.add(l);
        l.onInstallProgress(text, permille, running);
    }

    static void removeListener(Listener l) {
        listeners.remove(l);
    }

    static boolean running() {
        return running;
    }

    static void start(Context c, Catalog.Release r, Catalog.Release renderer) {
        pending = r;
        pendingRenderer = renderer;
        c.startForegroundService(new Intent(c, InstallService.class).setAction(ACTION_INSTALL));
    }

    private void publish(String t, int p, boolean r) {
        text = t;
        permille = p;
        running = r;
        main.post(() -> {
            for (Listener l : listeners) l.onInstallProgress(t, p, r);
        });
        long now = System.currentTimeMillis();
        if (r && now - lastNotify < 1000) return;
        lastNotify = now;
        nm.notify(2, notification(t, p, r));
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, getString(R.string.channel_install),
                NotificationManager.IMPORTANCE_LOW));
        if (intent != null && ACTION_CANCEL.equals(intent.getAction())) {
            cancelled = true;
            return START_NOT_STICKY;
        }
        startForeground(2, notification(getString(R.string.install_starting), 0, true),
                ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        final Catalog.Release r = pending;
        final Catalog.Release renderer = pendingRenderer;
        if (r == null || running) return START_NOT_STICKY;
        running = true;
        cancelled = false;
        PowerManager.WakeLock wake = getSystemService(PowerManager.class)
                .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "GuestDroid:install");
        wake.acquire(6 * 3600 * 1000L);
        new Thread(() -> {
            String title = r.describe();
            try {
                Installer.install(GuestService.guestHome(this), r, renderer, new Installer.Progress() {
                    @Override
                    public void update(int step, double f, String detail) {
                        int p = (int) Math.round(1000 * Math.max(0, Math.min(1, f)));
                        String t = title + "\n" + STEPS[step - 1] + ", " + p / 10 + " percent"
                                + (detail != null ? " (" + detail + ")" : "");
                        if (p != permille || !t.equals(text)) publish(t, p, true);
                    }

                    @Override
                    public boolean cancelled() {
                        return cancelled;
                    }
                });
                if (Guests.selected(this) == null) Guests.select(this, r.id());
                publish(getString(R.string.install_done, title), 1000, false);
            } catch (IOException e) {
                Log.w(TAG, "Install failed", e);
                publish(cancelled ? getString(R.string.install_cancelled, title)
                        : getString(R.string.install_failed, title, e.getMessage()), 0, false);
            } finally {
                wake.release();
                pending = null;
                main.post(() -> {
                    stopForeground(STOP_FOREGROUND_DETACH);
                    stopSelf();
                });
            }
        }, "Install").start();
        return START_NOT_STICKY;
    }

    private Notification notification(String t, int p, boolean r) {
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, VersionsActivity.class),
                PendingIntent.FLAG_IMMUTABLE);
        Notification.Builder b = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.stat_sys_download)
                .setContentTitle(t.contains("\n") ? t.substring(0, t.indexOf('\n')) : t)
                .setContentText(t.contains("\n") ? t.substring(t.indexOf('\n') + 1) : null)
                .setContentIntent(open)
                .setOnlyAlertOnce(true)
                .setOngoing(r);
        if (r) {
            b.setProgress(1000, p, false);
            PendingIntent cancel = PendingIntent.getService(this, 3,
                    new Intent(this, InstallService.class).setAction(ACTION_CANCEL), PendingIntent.FLAG_IMMUTABLE);
            b.addAction(new Notification.Action.Builder(null, getString(R.string.cancel), cancel).build());
        }
        return b.build();
    }
}
