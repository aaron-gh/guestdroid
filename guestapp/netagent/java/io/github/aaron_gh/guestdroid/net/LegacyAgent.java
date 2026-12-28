package io.github.aaron_gh.guestdroid.net;

import android.content.Context;
import android.net.LinkProperties;
import android.net.NetworkAgent;
import android.net.NetworkCapabilities;
import android.net.NetworkInfo;
import android.os.Looper;

/** Android 7 to 10: the constructor registers the network, described by a connected NetworkInfo. */
final class LegacyAgent extends NetworkAgent {

    private final int type;

    LegacyAgent(Context context, Looper looper, NetworkCapabilities nc, LinkProperties lp, int type) throws Exception {
        super(looper, context, NetApp.TAG, info(type, NetworkInfo.DetailedState.CONNECTED), nc, lp, 50);
        this.type = type;
    }

    /** Legacy types: 0 TYPE_MOBILE, 1 TYPE_WIFI, 9 TYPE_ETHERNET. */
    private static NetworkInfo info(int type, NetworkInfo.DetailedState state) throws Exception {
        String name = type == 1 ? "WIFI" : type == 0 ? "MOBILE" : "ETHERNET";
        NetworkInfo ni = NetworkInfo.class.getConstructor(int.class, int.class, String.class, String.class)
                .newInstance(type, 0, name, "");
        NetworkInfo.class.getMethod("setIsAvailable", boolean.class).invoke(ni, state == NetworkInfo.DetailedState.CONNECTED);
        NetworkInfo.class.getMethod("setDetailedState", NetworkInfo.DetailedState.class, String.class, String.class)
                .invoke(ni, state, null, null);
        return ni;
    }

    /** Ends the network (a legacy agent is not reused). */
    void disconnect() throws Exception {
        sendNetworkInfo(info(type, NetworkInfo.DetailedState.DISCONNECTED));
    }

    @Override
    protected void unwanted() {
    }
}
