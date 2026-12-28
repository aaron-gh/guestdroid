package io.github.aaron_gh.guestdroid.net;

import android.app.Application;
import android.net.LinkProperties;
import android.net.NetworkCapabilities;
import android.os.Build;
import android.os.HandlerThread;
import android.util.Log;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.IOException;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.net.InetAddress;

/**
 * Registers one network with the guest's ConnectivityService, so that apps see a connection,
 * and follows the host's network: /.gd/net (written by GuestDroid: connected, transport,
 * metered) and the DNS servers in /.gd/dns. A change ends the network and registers a new one, as
 * a real network change would. Traffic leaves through the host's network directly; this
 * network only describes it.
 */
public final class NetApp extends Application {
    static final String TAG = "GuestDroidNet";
    static final String IFACE = "eth0";
    private static Follower follower; // kept: the agent lives as long as the process

    @Override
    public void onCreate() {
        super.onCreate();
        HandlerThread t = new HandlerThread("GuestDroidNet");
        t.start();
        follower = new Follower(this, t.getLooper());
    }

    /** Follows the host's network on the given looper's thread. */
    static Object register(android.content.Context context, android.os.Looper looper) {
        follower = new Follower(context, looper);
        return follower;
    }

    static final class Follower {
        private final android.content.Context context;
        private final android.os.Handler handler;
        private final android.os.FileObserver observer;
        private Object agent;
        private String state = "";

        Follower(android.content.Context context, android.os.Looper looper) {
            this.context = context;
            handler = new android.os.Handler(looper);
            observer = new android.os.FileObserver("/.gd", android.os.FileObserver.CLOSE_WRITE | android.os.FileObserver.MOVED_TO) {
                @Override
                public void onEvent(int event, String path) {
                    if ("net".equals(path) || "dns".equals(path)) handler.post(Follower.this::update);
                }
            };
            observer.startWatching();
            handler.post(this::update);
        }

        private void update() {
            String next = read("/.gd/net") + "|" + read("/.gd/dns");
            if (next.equals(state)) return;
            state = next;
            java.util.Properties p = new java.util.Properties();
            try (java.io.FileReader r = new java.io.FileReader("/.gd/net")) {
                p.load(r);
            } catch (IOException e) {
                p.setProperty("connected", "1"); // older GuestDroid: always connected
            }
            end();
            if (!"1".equals(p.getProperty("connected"))) {
                Log.i(TAG, "host network down");
                return;
            }
            String transport = p.getProperty("transport", "ethernet");
            boolean metered = "1".equals(p.getProperty("metered"));
            try {
                NetworkCapabilities nc = capabilities(transport, metered);
                LinkProperties lp = linkProperties();
                if (Build.VERSION.SDK_INT >= 30) {
                    Agent a = new Agent(context, handler.getLooper(), nc, lp);
                    a.register();
                    a.markConnected();
                    agent = a;
                } else {
                    int type = "wifi".equals(transport) ? 1 : "cellular".equals(transport) ? 0 : 9;
                    agent = new LegacyAgent(context, handler.getLooper(), nc, lp, type);
                }
                Log.i(TAG, "network registered: " + transport + (metered ? ", metered" : ""));
            } catch (Throwable e) {
                Log.e(TAG, "cannot register the network", e);
            }
        }

        private void end() {
            Object a = agent;
            agent = null;
            if (a == null) return;
            try {
                if (a instanceof Agent) ((Agent) a).unregister();
                else ((LegacyAgent) a).disconnect();
            } catch (Throwable e) {
                Log.w(TAG, "ending the network: " + e);
            }
        }

        private static String read(String path) {
            StringBuilder sb = new StringBuilder();
            try (java.io.FileInputStream in = new java.io.FileInputStream(path)) {
                byte[] b = new byte[1024];
                int n;
                while ((n = in.read(b)) > 0) sb.append(new String(b, 0, n, "UTF-8"));
            } catch (IOException e) {
                return "";
            }
            return sb.toString();
        }
    }

    private static Object call(Object target, String name, Class<?>[] types, Object... args) throws Exception {
        Method m = target.getClass().getMethod(name, types);
        return m.invoke(target, args);
    }

    static NetworkCapabilities capabilities(String transport, boolean metered) throws Exception {
        NetworkCapabilities nc = NetworkCapabilities.class.getConstructor().newInstance();
        int t = "wifi".equals(transport) ? 1 : "cellular".equals(transport) ? 0 : 3; // TRANSPORT_*
        call(nc, "addTransportType", new Class<?>[] { int.class }, t);
        // INTERNET, NOT_METERED, NOT_RESTRICTED, TRUSTED, NOT_VPN, NOT_ROAMING, NOT_CONGESTED,
        // NOT_SUSPENDED, NOT_VCN_MANAGED (as the API level knows them)
        int[] caps = { 12, 11, 13, 14, 15, 18, 20, 21, 28 };
        int max = Build.VERSION.SDK_INT >= 31 ? 28 : Build.VERSION.SDK_INT >= 28 ? 21 : 17;
        for (int c : caps) {
            if (c > max || (c == 11 && metered)) continue;
            try {
                call(nc, "addCapability", new Class<?>[] { int.class }, c);
            } catch (Exception e) {
                Log.w(TAG, "capability " + c + ": " + e);
            }
        }
        try {
            call(nc, "setLinkUpstreamBandwidthKbps", new Class<?>[] { int.class }, 100000);
            call(nc, "setLinkDownstreamBandwidthKbps", new Class<?>[] { int.class }, 100000);
        } catch (Exception ignored) {
        }
        return nc;
    }

    static LinkProperties linkProperties() throws Exception {
        LinkProperties lp = new LinkProperties();
        call(lp, "setInterfaceName", new Class<?>[] { String.class }, IFACE);
        Class<?> la = Class.forName("android.net.LinkAddress");
        Object addr = la.getConstructor(String.class).newInstance("10.0.2.15/24");
        call(lp, "addLinkAddress", new Class<?>[] { la }, addr);
        Class<?> ri = Class.forName("android.net.RouteInfo");
        Object route = null;
        InetAddress gw = InetAddress.getByName("10.0.2.2");
        for (Constructor<?> c : ri.getConstructors()) {
            Class<?>[] p = c.getParameterTypes();
            if (p.length == 3 && p[0] == la && p[1] == InetAddress.class && p[2] == String.class) {
                route = c.newInstance(la.getConstructor(String.class).newInstance("0.0.0.0/0"), gw, IFACE);
            }
        }
        if (route == null) {
            Class<?> ip = Class.forName("android.net.IpPrefix");
            for (Constructor<?> c : ri.getConstructors()) {
                Class<?>[] p = c.getParameterTypes();
                if (p.length >= 3 && p[0] == ip && p[1] == InetAddress.class && p[2] == String.class) {
                    Object pre = ip.getConstructor(String.class).newInstance("0.0.0.0/0");
                    route = p.length == 3 ? c.newInstance(pre, gw, IFACE) : c.newInstance(pre, gw, IFACE, 1);
                }
            }
        }
        if (route != null) call(lp, "addRoute", new Class<?>[] { ri }, route);
        for (InetAddress dns : dnsServers()) {
            try {
                call(lp, "addDnsServer", new Class<?>[] { InetAddress.class }, dns);
            } catch (Exception e) {
                Log.w(TAG, "DNS server: " + e);
            }
        }
        return lp;
    }

    static java.util.List<InetAddress> dnsServers() {
        java.util.List<InetAddress> list = new java.util.ArrayList<>();
        try (BufferedReader r = new BufferedReader(new FileReader("/.gd/dns"))) {
            String line;
            while ((line = r.readLine()) != null) {
                line = line.trim();
                if (!line.isEmpty() && !line.contains("%")) list.add(InetAddress.getByName(line));
            }
        } catch (IOException ignored) {
        }
        if (list.isEmpty()) {
            try {
                list.add(InetAddress.getByName("8.8.8.8"));
            } catch (IOException ignored) {
            }
        }
        return list;
    }
}
