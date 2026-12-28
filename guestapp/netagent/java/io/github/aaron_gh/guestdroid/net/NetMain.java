package io.github.aaron_gh.guestdroid.net;

import android.content.Context;
import android.os.Looper;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;

/**
 * The network agent as an init service (app_process, user system), for guest images signed with
 * release keys: there the privileged app lacks NETWORK_FACTORY (signature), which the system uid
 * holds. Runs with a system context and keeps the agent until the process ends.
 */
public final class NetMain {
    private static Object agent;

    public static void main(String[] args) throws Exception {
        Looper.prepareMainLooper();
        Class<?> at = Class.forName("android.app.ActivityThread");
        Constructor<?> c = at.getDeclaredConstructor();
        c.setAccessible(true);
        Object thread = c.newInstance();
        Field cur = at.getDeclaredField("sCurrentActivityThread");
        cur.setAccessible(true);
        cur.set(null, thread);
        Context context = (Context) at.getMethod("getSystemContext").invoke(thread);
        agent = NetApp.register(context, Looper.myLooper());
        if (agent == null) System.exit(1);
        Looper.loop();
    }
}
