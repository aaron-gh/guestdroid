package io.github.aaron_gh.guestdroid;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.content.pm.Signature;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.MessageDigest;

/**
 * Screen readers for the guest. Backtalk's development build (as AAE offers it), checked
 * against Backtalk's signing certificate; it needs Android 8.0 or later.
 */
final class ScreenReaders {
    static final String BACKTALK_RELEASE = "https://api.github.com/repos/trypsynth/backtalk/releases/tags/dev";
    static final String BACKTALK_ASSET = "backtalk.apk";
    static final String BACKTALK_CERT_SHA256 = "8ddba1d5edf9b7470850b19f756e4755b6a4d99ee793d5d9b608918a91ba0eb0";
    static final int BACKTALK_MIN_API = 26;
    private static final long CHECK_EVERY_MS = 24L * 3600 * 1000;

    private ScreenReaders() {
    }

    /** The cached Backtalk APK, refreshed at most once a day; the cached copy when offline. */
    static File backtalk(Context c) throws IOException {
        File dir = new File(GuestService.guestHome(c), "apks");
        dir.mkdirs();
        File apk = new File(dir, "backtalk.apk");
        if (apk.exists() && System.currentTimeMillis() - apk.lastModified() < CHECK_EVERY_MS) return apk;
        try {
            JSONObject release = new JSONObject(get(BACKTALK_RELEASE));
            JSONArray assets = release.getJSONArray("assets");
            String url = null;
            for (int i = 0; i < assets.length(); i++) {
                JSONObject a = assets.getJSONObject(i);
                if (BACKTALK_ASSET.equals(a.getString("name"))) url = a.getString("browser_download_url");
            }
            if (url == null) throw new IOException("Backtalk's release has no " + BACKTALK_ASSET);
            File part = new File(dir, "backtalk.apk.part");
            download(url, part);
            if (!certificateMatches(c, part, BACKTALK_CERT_SHA256)) {
                part.delete();
                throw new IOException("The Backtalk download is not signed with Backtalk's key.");
            }
            if (!part.renameTo(apk)) throw new IOException("cannot store " + apk);
        } catch (IOException | org.json.JSONException e) {
            if (apk.exists()) return apk;
            throw e instanceof IOException ? (IOException) e : new IOException(e.getMessage(), e);
        }
        return apk;
    }

    static boolean certificateMatches(Context c, File apk, String sha256) {
        PackageInfo pi = c.getPackageManager().getPackageArchiveInfo(apk.getPath(),
                PackageManager.GET_SIGNING_CERTIFICATES);
        if (pi == null || pi.signingInfo == null) return false;
        Signature[] sigs = pi.signingInfo.hasMultipleSigners() ? pi.signingInfo.getApkContentsSigners()
                : pi.signingInfo.getSigningCertificateHistory();
        try {
            for (Signature s : sigs) {
                StringBuilder hex = new StringBuilder();
                for (byte b : MessageDigest.getInstance("SHA-256").digest(s.toByteArray())) hex.append(String.format("%02x", b));
                if (hex.toString().equalsIgnoreCase(sha256)) return true;
            }
        } catch (java.security.NoSuchAlgorithmException e) {
            return false;
        }
        return false;
    }

    /** The APK's accessibility service as "package/class", or null. */
    static String accessibilityService(Context c, File apk) {
        PackageInfo pi = c.getPackageManager().getPackageArchiveInfo(apk.getPath(), PackageManager.GET_SERVICES);
        if (pi == null || pi.services == null) return null;
        for (ServiceInfo s : pi.services)
            if ("android.permission.BIND_ACCESSIBILITY_SERVICE".equals(s.permission)) return pi.packageName + "/" + s.name;
        return null;
    }

    private static String get(String url) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setRequestProperty("Accept", "application/vnd.github+json");
        c.setRequestProperty("User-Agent", "GuestDroid");
        c.setConnectTimeout(30000);
        c.setReadTimeout(60000);
        if (c.getResponseCode() != 200) throw new IOException("HTTP " + c.getResponseCode() + " from " + url);
        try (InputStream in = c.getInputStream()) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            return out.toString("UTF-8");
        }
    }

    private static void download(String url, File to) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setRequestProperty("User-Agent", "GuestDroid");
        c.setConnectTimeout(30000);
        c.setReadTimeout(60000);
        if (c.getResponseCode() != 200) throw new IOException("HTTP " + c.getResponseCode() + " from " + url);
        try (InputStream in = c.getInputStream(); OutputStream out = new FileOutputStream(to)) {
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        }
    }
}
