package io.github.aaron_gh.guestdroid;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.BatteryManager;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * The host's network and battery, passed to the running guest. Network: rootfs/.gd/net and
 * .gd/dns, which the guest's network agent (guestapp/netagent) follows. Battery: BatteryService's
 * overrides ("dumpsys battery set"), through the guest shell once the guest has booted.
 */
final class HostState {
    private static final String TAG = "GuestDroid";

    private final Context context;
    private final File gd;
    private final GuestShell shell;
    private final ConnectivityManager cm;
    private final Object lock = new Object();
    private String battery = "";   // wanted: the commands for the current host state
    private String applied = "";
    private boolean running = true;
    private Thread worker;

    private final ConnectivityManager.NetworkCallback netCallback = new ConnectivityManager.NetworkCallback() {
        @Override
        public void onCapabilitiesChanged(Network network, NetworkCapabilities nc) {
            writeNetwork(nc, cm.getLinkProperties(network));
        }

        @Override
        public void onLinkPropertiesChanged(Network network, LinkProperties lp) {
            writeNetwork(cm.getNetworkCapabilities(network), lp);
        }

        @Override
        public void onLost(Network network) {
            writeNetwork(null, null);
        }
    };

    private final BroadcastReceiver batteryReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent i) {
            setBattery(i);
        }
    };

    HostState(Context context, File rootfs) {
        this.context = context.getApplicationContext();
        gd = new File(rootfs, ".gd");
        shell = new GuestShell(rootfs);
        cm = this.context.getSystemService(ConnectivityManager.class);
    }

    /** Writes the current network state (before the guest starts) and follows changes. */
    void start() {
        Network net = cm.getActiveNetwork();
        writeNetwork(net != null ? cm.getNetworkCapabilities(net) : null, net != null ? cm.getLinkProperties(net) : null);
        cm.registerDefaultNetworkCallback(netCallback);
        Intent sticky = context.registerReceiver(batteryReceiver, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        if (sticky != null) setBattery(sticky);
        worker = new Thread(this::applyLoop, "GuestHostState");
        worker.start();
    }

    void stop() {
        synchronized (lock) {
            running = false;
            lock.notifyAll();
        }
        try {
            cm.unregisterNetworkCallback(netCallback);
        } catch (RuntimeException ignored) {
        }
        try {
            context.unregisterReceiver(batteryReceiver);
        } catch (RuntimeException ignored) {
        }
    }

    // ---- network ----

    private synchronized void writeNetwork(NetworkCapabilities nc, LinkProperties lp) {
        boolean up = nc != null && nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET);
        String transport = "ethernet";
        if (up && nc.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) transport = "wifi";
        else if (up && nc.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) transport = "cellular";
        boolean metered = up && !nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
        StringBuilder dns = new StringBuilder();
        if (up && lp != null) {
            for (java.net.InetAddress a : lp.getDnsServers()) dns.append(a.getHostAddress()).append('\n');
        }
        // DNS first: the agent reads both when "net" changes.
        write("dns", dns.toString());
        write("net", "connected=" + (up ? 1 : 0) + "\ntransport=" + transport + "\nmetered=" + (metered ? 1 : 0) + "\n");
    }

    /** Replaces .gd/<name> (a rename, so readers see whole contents) if it changed. */
    private void write(String name, String text) {
        File to = new File(gd, name);
        byte[] b = text.getBytes(StandardCharsets.US_ASCII);
        try {
            if (to.exists() && java.util.Arrays.equals(java.nio.file.Files.readAllBytes(to.toPath()), b)) return;
            File tmp = new File(gd, name + ".tmp");
            try (OutputStream out = new FileOutputStream(tmp)) {
                out.write(b);
            }
            tmp.setReadable(true, false);
            if (!tmp.renameTo(to)) throw new IOException("cannot replace " + to);
        } catch (IOException e) {
            Log.w(TAG, "Host network state: " + e);
        }
    }

    // ---- battery ----

    private void setBattery(Intent i) {
        int level = i.getIntExtra(BatteryManager.EXTRA_LEVEL, -1), scale = i.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
        if (level < 0 || scale <= 0) return;
        int plugged = i.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
        int status = i.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN);
        int temp = i.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 250);
        // Level first, power sources last: BatteryService shuts the guest down if it is ever
        // unpowered at level 0 (a guest without a battery starts at 0).
        String s = "level " + Math.max(1, level * 100 / scale) + ";status " + status + ";temp " + temp
                + ";wireless " + ((plugged & BatteryManager.BATTERY_PLUGGED_WIRELESS) != 0 ? 1 : 0)
                + ";usb " + ((plugged & BatteryManager.BATTERY_PLUGGED_USB) != 0 ? 1 : 0)
                + ";ac " + ((plugged & BatteryManager.BATTERY_PLUGGED_AC) != 0 ? 1 : 0);
        synchronized (lock) {
            if (s.equals(battery)) return;
            battery = s;
            lock.notifyAll();
        }
    }

    private void applyLoop() {
        boolean booted = false;
        int api = 0;
        while (true) {
            String want;
            synchronized (lock) {
                try {
                    if (running && !booted) lock.wait(3000);
                    else if (running && battery.equals(applied)) lock.wait();
                } catch (InterruptedException e) {
                    return;
                }
                if (!running) return;
                want = battery;
            }
            if (want.isEmpty() || want.equals(applied) || !shell.available()) continue;
            try {
                if (!booted) {
                    if (!"1".equals(shell.run("getprop sys.boot_completed").trim())) continue;
                    booted = true;
                    api = Integer.parseInt(shell.run("getprop ro.build.version.sdk").trim());
                }
                StringBuilder cmd = new StringBuilder();
                for (String part : want.split(";")) {
                    // "temp" is known from Android 8.0.
                    if (part.startsWith("temp ") && api < 26) continue;
                    cmd.append("dumpsys battery set ").append(part).append(" >/dev/null; ");
                }
                shell.run(cmd.toString());
                applied = want;
            } catch (IOException | NumberFormatException e) {
                Log.w(TAG, "Host battery state: " + e);
                try {
                    Thread.sleep(3000);
                } catch (InterruptedException ie) {
                    return;
                }
            }
        }
    }
}
