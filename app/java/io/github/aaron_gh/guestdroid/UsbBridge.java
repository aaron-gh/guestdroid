package io.github.aaron_gh.guestdroid;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbManager;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.HashMap;
import java.util.Map;

/**
 * Host USB devices for the running guest. With the user's permission (the host asks), each
 * device is opened here; its node appears in the guest's /dev/bus/usb as a file holding its
 * descriptors, and gdsup gives guest programs the device itself when they first use it.
 */
final class UsbBridge {
    private static final String TAG = "GuestDroid";
    private static final String ACTION_PERMISSION = "io.github.aaron_gh.guestdroid.USB_PERMISSION";

    private final Context context;
    private final File rootfs;
    private final UsbManager usb;
    private final Map<String, UsbDeviceConnection> open = new HashMap<>();

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent i) {
            UsbDevice d = i.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice.class);
            if (d == null) return;
            String a = i.getAction();
            if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(a)) {
                attach(d);
            } else if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(a)) {
                detach(d.getDeviceName());
            } else if (ACTION_PERMISSION.equals(a) && i.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                attach(d);
            }
        }
    };

    UsbBridge(Context context, File rootfs) {
        this.context = context.getApplicationContext();
        this.rootfs = rootfs;
        usb = this.context.getSystemService(UsbManager.class);
    }

    void start() {
        if (usb == null) return;
        IntentFilter f = new IntentFilter();
        f.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        f.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        f.addAction(ACTION_PERMISSION);
        context.registerReceiver(receiver, f, Context.RECEIVER_NOT_EXPORTED);
        new File(rootfs, "dev/bus/usb").mkdirs();
        for (UsbDevice d : usb.getDeviceList().values()) attach(d);
    }

    void stop() {
        if (usb == null) return;
        try {
            context.unregisterReceiver(receiver);
        } catch (RuntimeException ignored) {
        }
        for (String name : open.keySet().toArray(new String[0])) detach(name);
    }

    private void attach(UsbDevice d) {
        String name = d.getDeviceName(); // /dev/bus/usb/BBB/DDD
        if (open.containsKey(name) || !name.startsWith("/dev/bus/usb/")) return;
        if (!usb.hasPermission(d)) {
            Intent i = new Intent(ACTION_PERMISSION).setPackage(context.getPackageName());
            usb.requestPermission(d, PendingIntent.getBroadcast(context, name.hashCode(), i,
                    PendingIntent.FLAG_MUTABLE | PendingIntent.FLAG_UPDATE_CURRENT));
            return;
        }
        UsbDeviceConnection c = usb.openDevice(d);
        if (c == null) {
            Log.w(TAG, "USB device " + name + " could not be opened");
            return;
        }
        File node = new File(rootfs, name.substring(1));
        File data;
        try {
            data = writePlaceholder(node, c.getRawDescriptors());
        } catch (IOException e) {
            Log.w(TAG, "USB device " + name + ": " + e);
            c.close();
            return;
        }
        if (!Native.usbAttach(data.getPath(), c.getFileDescriptor())) {
            Log.w(TAG, "USB device " + name + ": the guest is not running");
            node.delete();
            data.delete();
            c.close();
            return;
        }
        open.put(name, c);
        Log.i(TAG, "USB device " + name + " (" + d.getProductName() + ") passed to the guest");
    }

    /** The file with a device's descriptors (the guest's node links to it). */
    private File descriptorsFile(String nodeName) {
        return new File(rootfs, ".gd/usb/" + nodeName.replace('/', '-'));
    }

    /**
     * Writes the descriptors, then links the guest's node to them: the guest's USB host service
     * reacts to the node's creation and reads it at once. Returns the descriptors file (what
     * guest programs open, and gdsup recognizes).
     */
    private File writePlaceholder(File node, byte[] descriptors) throws IOException {
        if (descriptors == null) throw new IOException("no descriptors");
        String rel = node.getPath().substring(rootfs.getPath().length() + "/dev/bus/usb/".length());
        File data = descriptorsFile(rel);
        data.getParentFile().mkdirs();
        data.getParentFile().setExecutable(true, false);
        try (FileOutputStream out = new FileOutputStream(data)) {
            out.write(descriptors);
        }
        data.setReadable(true, false);
        data.setWritable(true, false);
        node.getParentFile().mkdirs();
        node.getParentFile().setExecutable(true, false);
        node.getParentFile().setReadable(true, false);
        node.delete();
        try {
            Os.symlink("/.gd/usb/" + data.getName(), node.getPath());
        } catch (ErrnoException e) {
            throw new IOException(e.getMessage(), e);
        }
        return data;
    }

    /** Testing (debuggable builds): a stand-in vendor-class device at /dev/bus/usb/001/099 whose device is /dev/null. */
    static void testDevice(Context c, File rootfs) throws IOException {
        byte[] d = new byte[] {
                0x12, 0x01, 0x00, 0x02, 0, 0, 0, 0x08, 0x6d, 0x04, 0x1c, (byte) 0xc3, 0x00, 0x01, 1, 2, 0, 1,
                0x09, 0x02, 0x19, 0x00, 0x01, 0x01, 0x00, (byte) 0xa0, 0x32,
                0x09, 0x04, 0x00, 0x00, 0x01, (byte) 0xff, 0x00, 0x00, 0x00,
                0x07, 0x05, (byte) 0x81, 0x02, 0x40, 0x00, 0x00 };
        UsbBridge b = new UsbBridge(c, rootfs);
        File node = new File(rootfs, "dev/bus/usb/001/099");
        File data = b.writePlaceholder(node, d);
        android.os.ParcelFileDescriptor pfd = android.os.ParcelFileDescriptor.open(new File("/dev/null"),
                android.os.ParcelFileDescriptor.MODE_READ_WRITE);
        Native.usbAttach(data.getPath(), pfd.getFd());
        pfd.close();
    }

    private void detach(String name) {
        UsbDeviceConnection c = open.remove(name);
        File node = new File(rootfs, name.substring(1));
        File data = descriptorsFile(name.substring("/dev/bus/usb/".length()));
        if (c != null) Native.usbDetach(data.getPath());
        node.delete();
        data.delete();
        if (c != null) c.close();
    }
}
