package io.github.aaron_gh.guestdroid;

import android.content.Context;
import android.content.SharedPreferences;

import java.util.HashSet;
import java.util.Set;

/** App settings: the chosen Android version and accepted licences. */
final class Guests {
    private static final String PREFS = "guestdroid";

    private Guests() {
    }

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static String selected(Context c) {
        return prefs(c).getString("selected", null);
    }

    static void select(Context c, String id) {
        prefs(c).edit().putString("selected", id).apply();
    }

    /** Licences are remembered by the SHA-1 of their text, as sdkmanager does. */
    static boolean licenceAccepted(Context c, String text) {
        return prefs(c).getStringSet("licences", new HashSet<>()).contains(sha1(text));
    }

    static void acceptLicence(Context c, String text) {
        Set<String> s = new HashSet<>(prefs(c).getStringSet("licences", new HashSet<>()));
        s.add(sha1(text));
        prefs(c).edit().putStringSet("licences", s).apply();
    }

    /**
     * Records the host screen's size (the maximum window bounds) in the display's natural
     * orientation (rotation 0), so a later guest panel holds every size seen (foldables).
     */
    static void rememberScreen(Context c, int width, int height, int rotation) {
        int w = rotation % 2 == 1 ? height : width, h = rotation % 2 == 1 ? width : height;
        String key = w + "x" + h;
        Set<String> seen = prefs(c).getStringSet("screens", new HashSet<>());
        if (seen.contains(key)) return;
        Set<String> s = new HashSet<>(seen);
        s.add(key);
        prefs(c).edit().putStringSet("screens", s).apply();
    }

    /** The screen sizes seen (natural orientation), as {width, height} pairs. */
    static java.util.List<int[]> screens(Context c) {
        java.util.List<int[]> out = new java.util.ArrayList<>();
        for (String k : prefs(c).getStringSet("screens", new HashSet<>())) {
            String[] p = k.split("x");
            try {
                out.add(new int[] { Integer.parseInt(p[0]), Integer.parseInt(p[1]) });
            } catch (RuntimeException ignored) {
            }
        }
        return out;
    }

    static String sha1(String text) {
        try {
            java.security.MessageDigest md = java.security.MessageDigest.getInstance("SHA-1");
            StringBuilder hex = new StringBuilder();
            for (byte b : md.digest(text.trim().getBytes(java.nio.charset.StandardCharsets.UTF_8)))
                hex.append(String.format("%02x", b));
            return hex.toString();
        } catch (java.security.NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }
}
