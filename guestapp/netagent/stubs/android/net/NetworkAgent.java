package android.net;

import android.content.Context;
import android.os.Looper;

/** Compile-time stand-in for the hidden or system API class (not packaged). */
public abstract class NetworkAgent {
    public NetworkAgent(Looper looper, Context context, String logTag, NetworkInfo ni,
            NetworkCapabilities nc, LinkProperties lp, int score) {
    }

    public NetworkAgent(Context context, Looper looper, String logTag, NetworkCapabilities nc,
            LinkProperties lp, int score, NetworkAgentConfig config, NetworkProvider provider) {
    }

    public Network register() {
        return null;
    }

    public void markConnected() {
    }

    public void unregister() {
    }

    protected void sendNetworkInfo(NetworkInfo ni) {
    }

    protected void unwanted() {
    }
}
