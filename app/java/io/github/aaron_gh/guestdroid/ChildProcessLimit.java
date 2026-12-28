package io.github.aaron_gh.guestdroid;

import android.content.Context;
import android.os.Build;
import android.provider.Settings;

/** Android 12 and later end apps' child processes beyond 32 (the phantom process limit). */
final class ChildProcessLimit {
    private ChildProcessLimit() {}

    /** True when the limit is on or cannot be read on Android 12 and later. */
    static boolean on(Context c) {
        if (Build.VERSION.SDK_INT < 31) return false;
        String v = null;
        try {
            v = Settings.Global.getString(c.getContentResolver(), "settings_enable_monitor_phantom_procs");
        } catch (RuntimeException ignored) {
        }
        // Developer options write "false" or, on some devices, "0" when the restriction is disabled.
        return !"false".equals(v) && !"0".equals(v);
    }
}
