// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.RouteInfo;
import android.util.Log;

import java.net.Inet4Address;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Android's default network, as iOS should see its own: whether the phone is online, over what,
 * and with which address families. Each change goes to ikernel as an 'IDNW' record over the
 * battery link (kernel/hostlink.h, kernel/sensors.h), where Network.framework's paths follow it
 * (kernel/bsd_net.cpp): satisfied while online, and asked again at each change.
 */
final class NetworkWatch {
    private static final String TAG = "iDroid";
    private static final int MAGIC = 0x574e4449;  // 'IDNW'
    static final int NONE = 0, WIFI = 1, CELLULAR = 2, ETHERNET = 3, OTHER = 4;
    private static boolean started;

    private static Network current;            // the default network, or null
    private static NetworkCapabilities caps;   // its capabilities, as last told
    private static LinkProperties props;       // its link properties, as last told

    private NetworkWatch() {}

    static synchronized void start(Context c) {
        if (started) return;
        Context app = c.getApplicationContext();
        ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
        if (cm == null) return;
        started = true;
        try {
            cm.registerDefaultNetworkCallback(new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network n) {
                    changed(app, n, null, null, false);
                }

                @Override
                public void onCapabilitiesChanged(Network n, NetworkCapabilities nc) {
                    changed(app, n, nc, null, false);
                }

                @Override
                public void onLinkPropertiesChanged(Network n, LinkProperties lp) {
                    changed(app, n, null, lp, false);
                }

                @Override
                public void onLost(Network n) {
                    changed(app, n, null, null, true);
                }
            });
        } catch (RuntimeException e) {  // (a system that refuses the callback: the kernel's own check stays)
            Log.w(TAG, "no network callback", e);
            started = false;
            return;
        }
        // Until the callback first says: what the system knows now.
        Network n = cm.getActiveNetwork();
        if (n != null) changed(app, n, cm.getNetworkCapabilities(n), cm.getLinkProperties(n), false);
        else publish(app, false, NONE, false, false, false);
    }

    private static synchronized void changed(Context app, Network n, NetworkCapabilities nc, LinkProperties lp,
                                             boolean lost) {
        if (lost) {
            if (!n.equals(current)) return;  // not the default one any more: its successor says
            current = null;
            caps = null;
            props = null;
            publish(app, false, NONE, false, false, false);
            return;
        }
        if (!n.equals(current)) {
            current = n;
            caps = null;
            props = null;
        }
        if (nc != null) caps = nc;
        if (lp != null) props = lp;
        if (caps == null || props == null) {
            ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
            if (caps == null && cm != null) caps = cm.getNetworkCapabilities(n);
            if (props == null && cm != null) props = cm.getLinkProperties(n);
        }
        boolean connected = caps != null && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET);
        int transport = OTHER;
        if (caps != null) {
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) transport = WIFI;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) transport = CELLULAR;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) transport = ETHERNET;
        }
        boolean metered = caps != null && !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
        boolean v4 = false, v6 = false;
        if (props != null) {
            for (RouteInfo r : props.getRoutes()) {
                if (!r.isDefaultRoute()) continue;
                InetAddress d = r.getDestination().getAddress();
                if (d instanceof Inet4Address) v4 = true;
                else if (d instanceof Inet6Address) v6 = true;
            }
        }
        publish(app, connected, connected ? transport : NONE, metered, v4, v6);
    }

    private static void publish(Context app, boolean connected, int transport, boolean metered, boolean v4,
                                boolean v6) {
        ByteBuffer b = ByteBuffer.allocate(40).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(MAGIC);
        b.putInt(connected ? 1 : 0);
        b.putInt(transport);
        b.putInt(metered ? 1 : 0);
        b.putInt(v4 ? 1 : 0);
        b.putInt(v6 ? 1 : 0);
        BatteryLink.post(app, b.array());  // the four reserved words stay 0
    }
}
