package io.github.aaron_gh.guestdroid.net;

import android.content.Context;
import android.net.LinkProperties;
import android.net.NetworkAgent;
import android.net.NetworkAgentConfig;
import android.net.NetworkCapabilities;
import android.os.Looper;

/** Android 11 and later: registered with register(), then markConnected(). */
final class Agent extends NetworkAgent {
    Agent(Context context, Looper looper, NetworkCapabilities nc, LinkProperties lp) {
        super(context, looper, NetApp.TAG, nc, lp, 50, new NetworkAgentConfig.Builder().build(), null);
    }
}
