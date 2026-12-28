package io.github.aaron_gh.guestdroid;

/** Android version names for API levels. */
final class Versions {
    private Versions() {
    }

    static String name(String apiLevel) {
        int dot = apiLevel.indexOf('.');
        int api;
        try {
            api = Integer.parseInt(dot < 0 ? apiLevel : apiLevel.substring(0, dot));
        } catch (NumberFormatException e) {
            return "Android";
        }
        switch (api) {
            case 24: return "Android 7.0";
            case 25: return "Android 7.1";
            case 26: return "Android 8.0";
            case 27: return "Android 8.1";
            case 28: return "Android 9";
            case 32: return "Android 12L";
            default:
                if (api >= 29 && api <= 31) return "Android " + (api - 19); // 10, 11, 12
                return api >= 33 ? "Android " + (api - 20) : "Android"; // 13 and later

        }
    }
}
