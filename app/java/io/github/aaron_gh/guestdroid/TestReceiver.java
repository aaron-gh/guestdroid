package io.github.aaron_gh.guestdroid;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.util.Log;

import java.io.IOException;
import java.util.List;

/**
 * Debuggable builds: starts and stops the guest and installs versions without the app's screens
 * coming to the front (testing). Android 12 and later let a background app start a foreground
 * service only while it is on the temporary allowlist:
 *
 * <pre>
 * adb shell cmd deviceidle tempwhitelist -d 60000 io.github.aaron_gh.guestdroid
 * adb shell am broadcast -n io.github.aaron_gh.guestdroid/.TestReceiver -a io.github.aaron_gh.guestdroid.test.START [--es version ID]
 * adb shell am broadcast -n io.github.aaron_gh.guestdroid/.TestReceiver -a io.github.aaron_gh.guestdroid.test.STOP
 * adb shell am broadcast -n io.github.aaron_gh.guestdroid/.TestReceiver -a io.github.aaron_gh.guestdroid.test.INSTALL --es path PATH
 * </pre>
 *
 * INSTALL accepts Google's licence for the image (and for the renderer's image, if needed).
 */
public final class TestReceiver extends BroadcastReceiver {
    private static final String P = "io.github.aaron_gh.guestdroid.test.";

    @Override
    public void onReceive(Context c, Intent intent) {
        if ((c.getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) == 0 || intent.getAction() == null) return;
        Context app = c.getApplicationContext();
        switch (intent.getAction()) {
        case P + "START": {
            String v = intent.getStringExtra("version");
            if (v != null && Installer.installed(GuestService.guestHome(app), v)) Guests.select(app, v);
            if (GuestService.state() != GuestService.State.RUNNING && GuestService.state() != GuestService.State.STARTING) {
                app.startForegroundService(new Intent(app, GuestService.class).setAction(GuestService.ACTION_START));
            }
            break;
        }
        case P + "STOP":
            app.startService(new Intent(app, GuestService.class).setAction(GuestService.ACTION_STOP));
            break;
        case P + "INSTALL": {
            String path = intent.getStringExtra("path");
            PendingResult result = goAsync();
            new Thread(() -> {
                try {
                    List<Catalog.Release> all = Catalog.load(app.getCacheDir());
                    for (Catalog.Release r : all) {
                        if (!r.path.equals(path)) continue;
                        Catalog.Release renderer = Renderer.needed(r.api) ? Renderer.source(all) : null;
                        if (r.licenceText != null) Guests.acceptLicence(app, r.licenceText);
                        if (renderer != null && renderer.licenceText != null) Guests.acceptLicence(app, renderer.licenceText);
                        InstallService.start(app, r, renderer);
                        return;
                    }
                    Log.w("GuestDroid", "No such version: " + path);
                } catch (IOException e) {
                    Log.w("GuestDroid", "Catalogue", e);
                } finally {
                    result.finish();
                }
            }, "TestInstall").start();
            break;
        }
        default:
            break;
        }
    }
}
