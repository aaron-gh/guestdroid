package io.github.aaron_gh.guestdroid;

import android.util.Xml;

import org.xmlpull.v1.XmlPullParser;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Android versions Google offers as arm64-v8a emulator system images, from the SDK repository's
 * sys-img2-4.xml catalogues (as AAE reads them): stable channel, newest revision per package, no
 * SDK extension or 16 KB page variants, Android 7.0 (API 24) and later.
 */
final class Catalog {
    static final String REPOSITORY = "https://dl.google.com/android/repository/sys-img";
    static final int MIN_API = 24;
    private static final long MAX_AGE_MS = 24L * 3600 * 1000;
    /** Catalogue folders, in order of preference for the same Android version. */
    static final String[] TAGS = { "default", "google_apis", "google_apis_playstore" };

    static final class Release {
        String path;        // e.g. system-images;android-25;default;arm64-v8a
        String apiLevel;    // "25", "36.1"
        int api;            // major API level
        String tag;
        int revision;
        String url;
        long size;
        String sha1;
        String licenceId;
        String licenceText;

        /** Directory name for the installed copy. */
        String id() {
            return "android-" + apiLevel + "-" + tag;
        }

        String describe() {
            return Versions.name(apiLevel) + " (API " + apiLevel + ")" + tagName();
        }

        String tagName() {
            switch (tag) {
                case "google_apis": return ", Google APIs";
                case "google_apis_playstore": return ", Google Play";
                default: return "";
            }
        }
    }

    private Catalog() {
    }

    static String folder(String tag) {
        return "default".equals(tag) ? "android" : tag;
    }

    /** All releases, newest first. Uses cached catalogues for a day, or when offline. */
    static List<Release> load(File cacheDir) throws IOException {
        List<Release> all = new ArrayList<>();
        IOException last = null;
        for (String tag : TAGS) {
            try {
                File xml = fetch(cacheDir, tag);
                try (InputStream in = new FileInputStream(xml)) {
                    parse(in, tag, all);
                }
            } catch (IOException e) {
                last = e;
            }
        }
        if (all.isEmpty() && last != null) throw last;
        // Newest revision per package path.
        Map<String, Release> newest = new HashMap<>();
        for (Release r : all) {
            Release o = newest.get(r.path);
            if (o == null || r.revision > o.revision) newest.put(r.path, r);
        }
        List<Release> list = new ArrayList<>(newest.values());
        Collections.sort(list, (a, b) -> {
            int c = Double.compare(Double.parseDouble(b.apiLevel), Double.parseDouble(a.apiLevel));
            if (c != 0) return c;
            return Integer.compare(tagRank(a.tag), tagRank(b.tag));
        });
        return list;
    }

    private static int tagRank(String tag) {
        for (int i = 0; i < TAGS.length; i++) if (TAGS[i].equals(tag)) return i;
        return TAGS.length;
    }

    private static File fetch(File cacheDir, String tag) throws IOException {
        File f = new File(cacheDir, "sys-img-" + tag + ".xml");
        if (f.exists() && System.currentTimeMillis() - f.lastModified() < MAX_AGE_MS) return f;
        File part = new File(cacheDir, f.getName() + ".part");
        try {
            HttpURLConnection c = (HttpURLConnection) new URL(REPOSITORY + "/" + folder(tag) + "/sys-img2-4.xml").openConnection();
            c.setConnectTimeout(30000);
            c.setReadTimeout(60000);
            if (c.getResponseCode() != 200) throw new IOException("HTTP " + c.getResponseCode());
            try (InputStream in = c.getInputStream(); OutputStream out = new FileOutputStream(part)) {
                byte[] buf = new byte[65536];
                int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            }
            if (!part.renameTo(f)) throw new IOException("cannot store " + f);
        } catch (IOException e) {
            if (f.exists()) return f; // offline: the old copy
            throw e;
        }
        return f;
    }

    static void parse(InputStream in, String tag, List<Release> out) throws IOException {
        try {
            XmlPullParser p = Xml.newPullParser();
            p.setFeature(XmlPullParser.FEATURE_PROCESS_NAMESPACES, false);
            p.setInput(in, null);
            Map<String, String> licences = new HashMap<>();
            Set<String> stable = new HashSet<>();
            Release r = null;
            String channel = null;
            boolean inArchive = false;
            String hostOs = null;
            String abi = null;
            boolean pageSize16k = false;
            int ev;
            while ((ev = p.next()) != XmlPullParser.END_DOCUMENT) {
                if (ev != XmlPullParser.START_TAG) {
                    if (ev == XmlPullParser.END_TAG && "remotePackage".equals(p.getName()) && r != null) {
                        boolean ok = r.url != null && r.sha1 != null && "arm64-v8a".equals(abi) && tag.equals(r.tag)
                                && r.api >= MIN_API && !r.path.contains("-ext") && !r.path.contains("ps16k")
                                && !pageSize16k && stable.contains(channel == null ? "channel-0" : channel);
                        if (ok) {
                            r.licenceText = licences.get(r.licenceId);
                            r.url = REPOSITORY + "/" + folder(tag) + "/" + r.url;
                            out.add(r);
                        }
                        r = null;
                    } else if (ev == XmlPullParser.END_TAG && "archive".equals(p.getName())) {
                        inArchive = false;
                    }
                    continue;
                }
                switch (p.getName()) {
                    case "license": {
                        String id = p.getAttributeValue(null, "id");
                        licences.put(id, p.nextText());
                        break;
                    }
                    case "channel": {
                        String id = p.getAttributeValue(null, "id");
                        if ("stable".equals(p.nextText().trim())) stable.add(id);
                        break;
                    }
                    case "remotePackage":
                        r = new Release();
                        r.path = p.getAttributeValue(null, "path");
                        channel = null;
                        abi = null;
                        pageSize16k = false;
                        break;
                    case "api-level":
                        if (r != null) {
                            r.apiLevel = p.nextText().trim();
                            r.api = (int) Double.parseDouble(r.apiLevel.replaceAll("[^0-9.].*", ""));
                        }
                        break;
                    case "codename":
                        if (r != null) r.api = -1; // previews are not offered
                        break;
                    case "id":
                        if (r != null && r.tag == null) r.tag = p.nextText().trim();
                        else if (r != null && "page_size_16kb".equals(p.nextText().trim())) pageSize16k = true;
                        break;
                    case "abi":
                        if (r != null) abi = p.nextText().trim();
                        break;
                    case "major":
                        if (r != null && r.revision == 0 && !inArchive) r.revision = parseInt(p.nextText());
                        break;
                    case "uses-license":
                        if (r != null) r.licenceId = p.getAttributeValue(null, "ref");
                        break;
                    case "channelRef":
                        channel = p.getAttributeValue(null, "ref");
                        break;
                    case "archive":
                        inArchive = true;
                        hostOs = null;
                        break;
                    case "host-os":
                        hostOs = p.nextText().trim();
                        break;
                    case "size":
                        if (r != null && inArchive && hostOs == null) r.size = Long.parseLong(p.nextText().trim());
                        break;
                    case "checksum":
                        if (r != null && inArchive && hostOs == null) r.sha1 = p.nextText().trim();
                        break;
                    case "url":
                        if (r != null && inArchive && hostOs == null) r.url = p.nextText().trim();
                        break;
                    default:
                        break;
                }
            }
        } catch (org.xmlpull.v1.XmlPullParserException e) {
            throw new IOException("Bad catalogue: " + e.getMessage(), e);
        }
    }

    private static int parseInt(String s) {
        try {
            return Integer.parseInt(s.trim());
        } catch (NumberFormatException e) {
            return 0;
        }
    }
}
