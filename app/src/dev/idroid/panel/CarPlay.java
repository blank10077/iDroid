// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.wifi.WifiNetworkSpecifier;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;

import java.io.DataInputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.net.Inet4Address;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/**
 * An explicitly selected, bonded accessory can hand off from RFCOMM to a
 * local-only Wi-Fi network. Android owns the association and any confirmation
 * prompt. Never change the process default network or save the passphrase.
 */
final class CarPlay {
    private static final String TAG = "iDroidCarPlay";
    private static volatile CarPlay current;
    private static int sequence;  // main handler, never zero on the wire
    private final Context app;
    private final ConnectivityManager cm;
    private final Handler main = new Handler(Looper.getMainLooper());
    private Request request; // main handler only
    private volatile Link link;
    private LocalSocket bound;
    private LocalServerSocket server;

    static final class Link {
        final Network network;
        final NetworkCapabilities caps;
        final LinkProperties props;
        final String ssid;
        final byte[] peer;
        final int session;

        Link(Network network, NetworkCapabilities caps, LinkProperties props, String ssid, byte[] peer, int session) {
            this.network = network;
            this.caps = caps;
            this.props = props;
            this.ssid = ssid;
            this.peer = peer;
            this.session = session;
        }
    }

    private CarPlay(Context context) {
        app = context.getApplicationContext();
        cm = app.getSystemService(ConnectivityManager.class);
    }

    static synchronized void configure(Context c, boolean enable) {
        stop();
        if (enable && Build.VERSION.SDK_INT >= 36 && BluetoothLink.supported(c)) {
            CarPlay next = new CarPlay(c);
            if (next.cm != null) current = next;
        }
    }

    static boolean enabled(Context context) {
        return current != null && Device.current(context) == Device.PHONE;
    }

    static synchronized void stop() {
        CarPlay old = current;
        if (old == null) return;
        current = null;
        old.link = null;
        old.closeServer();
        old.main.post(() -> old.release(old.request));
    }

    // Only CarPlayStartSession has a complete endpoint. An earlier Wi-Fi
    // configuration alone must not trigger association or grant a subnet.
    static BluetoothHandoff.Target handoffTarget() {
        CarPlay owner = current;
        if (owner == null) return null;
        return (ssid, passphrase, host, port) -> {
            if (current != owner || port < 1 || port > 65535) return;
            byte[] peer = CarPlayRoute.ipv4(host);
            if (peer != null) owner.main.post(() -> owner.join(ssid, passphrase, peer));
        };
    }

    static void leave(int session) {
        CarPlay owner = current;
        if (owner == null) return;
        owner.main.post(() -> {
            Request req = owner.request;
            if (req != null && session != 0 && req.session == session) owner.release(req);
        });
    }

    private boolean vpnActive() {
        try {
            Network active = cm.getActiveNetwork();
            if (active == null) return false;
            NetworkCapabilities caps = cm.getNetworkCapabilities(active);
            return caps == null || caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)
                    || !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN);
        } catch (RuntimeException unavailable) {
            return true;
        }
    }

    static Link route() {
        CarPlay owner = current;
        if (owner == null) return null;
        Link route = owner.link;
        if (route == null) return null;
        if (owner.vpnActive()) {
            leave(route.session);
            return null;
        }
        return current == owner && owner.link == route ? route : null;
    }

    private void join(String ssid, String passphrase, byte[] peer) {
        if (current != this || vpnActive() || ssid == null || ssid.isEmpty()
                || ssid.getBytes(StandardCharsets.UTF_8).length > 32
                || passphrase == null || passphrase.length() < 8 || passphrase.length() > 63) return;
        if (request != null && request.ssid.equals(ssid) && Arrays.equals(request.peer, peer)) return;
        release(request);
        Request next = new Request(ssid, peer);
        try {
            WifiNetworkSpecifier spec = new WifiNetworkSpecifier.Builder()
                    .setSsid(ssid).setWpa2Passphrase(passphrase).build();
            NetworkRequest req = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .setNetworkSpecifier(spec).build();
            if (!startServer()) return;
            request = next;
            cm.requestNetwork(req, next, main, 45000);
            next.waitForAddress();
            Log.i(TAG, "Requested head unit Wi-Fi");
        } catch (RuntimeException | IOException failure) {
            // Framework exception messages can contain the network specifier.
            Log.w(TAG, "Unable to request head unit Wi-Fi");
            release(next);
        }
    }

    private void release(Request expected) {
        if (expected == null || request != expected) return;
        main.removeCallbacks(expected.expiry);
        request = null;
        link = null;
        try { cm.unregisterNetworkCallback(expected); } catch (RuntimeException ignored) { }
        if (current == this) WifiLink.refresh();
    }

    private final class Request extends ConnectivityManager.NetworkCallback {
        final String ssid;
        final byte[] peer;
        Network network;
        NetworkCapabilities caps;
        LinkProperties props;
        int session;
        private final Runnable expiry = () -> release(this);
        private boolean waiting;

        // Android's request timeout ends at onAvailable. An AP without a
        // usable address must not hold an association indefinitely.
        void waitForAddress() {
            if (waiting) return;
            waiting = true;
            main.postDelayed(expiry, 45000);
        }

        Request(String ssid, byte[] peer) {
            super(ConnectivityManager.NetworkCallback.FLAG_INCLUDE_LOCATION_INFO);
            this.ssid = ssid;
            this.peer = peer;
        }

        boolean active() { return current == CarPlay.this && request == this; }

        @Override public void onAvailable(Network n) {
            if (!active() || n.equals(network)) return;
            network = n;
            caps = null;
            props = null;
            if (++sequence == 0) ++sequence;
            session = sequence;
            waitForAddress();
            if (link != null) {
                link = null;
                WifiLink.refresh();
            }
        }

        @Override public void onLinkPropertiesChanged(Network n, LinkProperties p) {
            if (!active() || !n.equals(network)) return;
            props = p;
            publish();
        }

        @Override public void onCapabilitiesChanged(Network n, NetworkCapabilities c) {
            if (!active() || !n.equals(network)) return;
            caps = c;
            publish();
        }

        private void publish() {
            if (props == null || caps == null) return;
            if (!caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                    || !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    || caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) || vpnActive()) {
                release(this);
                return;
            }
            boolean onLink = false;
            for (LinkAddress addr : props.getLinkAddresses()) {
                if (addr.getAddress() instanceof Inet4Address && !addr.getAddress().isLoopbackAddress()) {
                    onLink = CarPlayRoute.onLink(addr.getAddress().getAddress(), addr.getPrefixLength(), peer);
                    break; // WifiLink publishes the first non-loopback IPv4 address
                }
            }
            if (onLink) {
                main.removeCallbacks(expiry);
                waiting = false;
                if (link == null) Log.i(TAG, "Head unit network ready");
                link = new Link(network, caps, props, ssid, peer, session);
            } else {
                link = null;
                waitForAddress();
            }
            WifiLink.refresh();
        }

        @Override public void onLost(Network n) {
            if (active() && n.equals(network)) release(this);
        }

        @Override public void onUnavailable() {
            if (active()) release(this);
        }
    }

    // The guest cannot name a Network or choose the app's default route.
    // Bind one unconnected descriptor from ikernel for this exact session.
    private synchronized boolean startServer() throws IOException {
        if (current != this) return false;
        if (server != null) return true;
        File path = new File(WifiLink.socketPath(app).getPath() + ".bind");
        try {
            StructStat st = Os.lstat(path.getPath());
            if (!OsConstants.S_ISSOCK(st.st_mode) || st.st_uid != android.os.Process.myUid()
                    || !path.delete()) throw new IOException("Wi-Fi socket occupied");
        } catch (ErrnoException e) {
            if (e.errno != OsConstants.ENOENT) throw new IOException(e);
        }
        bound = new LocalSocket(LocalSocket.SOCKET_STREAM);
        try {
            bound.bind(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            LocalServerSocket listener = new LocalServerSocket(bound.getFileDescriptor());
            server = listener;
            new Thread(() -> serve(listener), "carplay-bind").start();
            return true;
        } catch (IOException | RuntimeException e) {
            closeServer();
            throw e;
        }
    }

    private synchronized void closeServer() {
        if (server != null) try { server.close(); } catch (IOException ignored) { }
        if (bound != null) try { bound.close(); } catch (IOException ignored) { }
        server = null;
        bound = null;
    }

    private void serve(LocalServerSocket listener) {
        while (current == this) {
            LocalSocket client;
            try { client = listener.accept(); } catch (IOException closed) { return; }
            try (LocalSocket owned = client) {
                if (owned.getPeerCredentials().getUid() != android.os.Process.myUid()) continue;
                owned.setSoTimeout(500);
                DataInputStream input = new DataInputStream(new LocalSocketInput(owned.getInputStream()));
                int op = input.read();
                FileDescriptor[] fds = owned.getAncillaryFileDescriptors();
                boolean ok = false;
                try {
                    if (op == 'B' && fds != null && fds.length == 1) {
                        int id = Integer.reverseBytes(input.readInt());
                        Link selected = route();
                        if (current == this && selected != null && selected.session == id
                                && OsConstants.S_ISSOCK(Os.fstat(fds[0]).st_mode)) {
                            selected.network.bindSocket(fds[0]);
                            Link now = route();
                            ok = current == this && now != null && id == now.session
                                    && selected.network.equals(now.network);
                        }
                    }
                } catch (IOException | ErrnoException | RuntimeException unavailable) {
                    ok = false;
                } finally {
                    if (fds != null) for (FileDescriptor fd : fds) {
                        if (fd != null) try { Os.close(fd); } catch (ErrnoException ignored) { }
                    }
                }
                owned.getOutputStream().write(ok ? '1' : '0');
            } catch (IOException | RuntimeException ignored) { }
        }
    }
}
