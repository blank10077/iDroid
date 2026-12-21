// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothServerSocket;
import android.bluetooth.BluetoothSocket;
import android.bluetooth.EncryptionStatus;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.MacAddress;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;

import java.io.Closeable;
import java.io.IOException;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.HashMap;
import java.util.UUID;

/** One foreground Classic inquiry, with an optional secure inbound Wireless iAP connection. */
final class BluetoothCarPlay extends BroadcastReceiver {
    // Device role of the Wireless iAP service observed on 24B156. The
    // guest-facing accessory end uses the complementary UUID in BluetoothSink.
    private static final UUID DEVICE = UUID.fromString("00000000-deca-fade-deca-deafdecacafe");
    private final Activity activity;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Runnable timeout = this::close;
    private final HashMap<BluetoothDevice, Integer> sizes = new HashMap<>();
    private final int generation = Kernel.generation();
    private final long deadline = SystemClock.elapsedRealtime() + BluetoothDiscovery.BondWindow.VISIBLE_SECONDS * 1000L;
    private volatile BluetoothServerSocket server;
    private volatile BluetoothSocket pending;
    private volatile BluetoothSocket reported;
    private volatile boolean closed;
    private boolean registered;

    BluetoothCarPlay(Activity activity) {
        this.activity = activity;
    }

    boolean active() {
        return !closed && generation == Kernel.generation() && Kernel.carPlayBluetooth()
                && SystemClock.elapsedRealtime() < deadline;
    }

    boolean waitingForSelection() {
        return active() && pending != null;
    }

    // Main thread. Register before listening so Android 16 can tell us the
    // negotiated key size. A pre-existing physical connection may not emit
    // this broadcast again. In that case the size stays unknown.
    void listen() {
        try {
            BluetoothAdapter adapter = BluetoothLink.adapter(activity);
            if (adapter == null || !adapter.isEnabled()) {
                close();
                return;
            }
            IntentFilter filter = new IntentFilter(BluetoothDevice.ACTION_ENCRYPTION_CHANGE);
            filter.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
            filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
            activity.registerReceiver(this, filter, Manifest.permission.BLUETOOTH_PRIVILEGED,
                    null, Context.RECEIVER_EXPORTED);
            registered = true;
            main.postDelayed(timeout, BluetoothDiscovery.BondWindow.VISIBLE_SECONDS * 1000L);
            new Thread(() -> accept(adapter), "bt-carplay-listen").start();
        } catch (RuntimeException unavailable) {
            close();
        }
    }

    private void accept(BluetoothAdapter adapter) {
        try (BluetoothServerSocket listener = adapter.listenUsingRfcommWithServiceRecord("Wireless iAP", DEVICE)) {
            server = listener;
            if (!active()) return;
            while (active()) {
                BluetoothSocket incoming = listener.accept();
                if (incoming == null) break;
                if (!main.post(() -> offer(incoming))) release(incoming);
            }
        } catch (IOException | RuntimeException unavailable) {
            if (active()) main.post(this::close);
        }
    }

    private static boolean bonded(BluetoothSocket s) {
        BluetoothDevice peer = s.getRemoteDevice();
        return s.isConnected() && s.getConnectionType() == BluetoothSocket.TYPE_RFCOMM
                && peer != null && peer.getBondState() == BluetoothDevice.BOND_BONDED
                && (Build.VERSION.SDK_INT < 37 || peer.getBondStatus(BluetoothDevice.TRANSPORT_BREDR) != null);
    }

    private void offer(BluetoothSocket socket) {
        try {
            if (active() && activity.hasWindowFocus() && BluetoothLink.permitted(activity) && bonded(socket)) {
                BluetoothSocket old = pending;
                pending = socket;
                release(old);
                return;
            }
        } catch (RuntimeException unavailable) { }
        release(socket);
    }

    // The scan worker can report just the incoming accessory. It never
    // enumerates Android's other bonds or opens a physical connection.
    byte[] record() {
        BluetoothSocket socket = pending;
        if (socket == null || !active() || !bonded(socket)) return null;
        BluetoothDevice device = socket.getRemoteDevice();
        BluetoothClass cls = device.getBluetoothClass();
        if (cls == null) return null;
        byte[] record = BluetoothDiscovery.accessory(MacAddress.fromString(device.getAddress()).toByteArray(),
                BluetoothInquiry.deviceClass(cls), 0, device.getName());
        if (record != null) reported = socket;
        return record;
    }

    // Main thread. BluetoothPairing checks the guest's foreground input and
    // requires an existing guest association or its normal SSP confirmation.
    Session take(byte[] request) {
        BluetoothSocket socket = pending;
        if (socket == null || socket != reported || !active() || !BluetoothLink.permitted(activity)) return null;
        BluetoothDevice peer = socket.getRemoteDevice();
        if (!Arrays.equals(MacAddress.fromString(peer.getAddress()).toByteArray(),
                Arrays.copyOfRange(request, 1, 7)) || !bonded(socket)) return null;
        pending = null;
        Session result = new Session(socket, sizes.getOrDefault(peer, 0));
        close();
        return result;
    }

    @Override public void onReceive(Context context, Intent intent) {
        if (!active()) return;
        if (BluetoothAdapter.ACTION_STATE_CHANGED.equals(intent.getAction())) {
            close();
            return;
        }
        BluetoothDevice peer = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
        if (peer == null || intent.getIntExtra(BluetoothDevice.EXTRA_TRANSPORT, BluetoothDevice.TRANSPORT_AUTO)
                != BluetoothDevice.TRANSPORT_BREDR) return;
        if (BluetoothDevice.ACTION_ENCRYPTION_CHANGE.equals(intent.getAction())
                && intent.getBooleanExtra(BluetoothDevice.EXTRA_ENCRYPTION_ENABLED, false)
                && intent.getIntExtra(BluetoothDevice.EXTRA_ENCRYPTION_STATUS, -1) == 0) {
            int size = intent.getIntExtra(BluetoothDevice.EXTRA_KEY_SIZE, 0);
            if (sizes.size() < 16 || sizes.containsKey(peer)) sizes.put(peer, size);
        } else {
            sizes.remove(peer);
            if (pending != null && peer.equals(pending.getRemoteDevice())) {
                release(pending);
                pending = null;
            }
        }
    }

    void close() {
        if (closed) return;
        closed = true;
        main.removeCallbacks(timeout);
        if (registered) activity.unregisterReceiver(this);
        release(server);
        release(pending);
        pending = null;
        reported = null;
        sizes.clear();
    }

    private static void release(Closeable socket) {
        if (socket != null) try { socket.close(); } catch (IOException ignored) { }
    }

    // One selected socket, never reused for another guest RFCOMM port. A
    // bounded reader queue leaves all BluetoothSink calls on its owner thread.
    static final class Session implements BluetoothRfcomm.Factory, BluetoothRfcomm.Accessory {
        final BluetoothDevice peer;
        private final BluetoothSocket socket;
        private final int observedSize;
        private final long openBy = SystemClock.elapsedRealtime() + 30_000;
        private volatile boolean closed;
        private BluetoothRfcomm.Reader reader;
        private OutputStream output;

        Session(BluetoothSocket socket, int observedSize) {
            this.socket = socket;
            this.peer = socket.getRemoteDevice();
            this.observedSize = observedSize;
        }

        // A connected socket accepted by listenUsingRfcommWithServiceRecord
        // is secure. -1 rejects a lost link or invalid metadata, 0 means the
        // public API did not supply the size, never an invented value.
        int keySize() {
            if (closed || (reader == null && SystemClock.elapsedRealtime() >= openBy) || !bonded(socket)) return -1;
            int size = observedSize;
            if (Build.VERSION.SDK_INT >= 37) {
                EncryptionStatus status = peer.getEncryptionStatus(BluetoothDevice.TRANSPORT_BREDR);
                if (status == null || status.getAlgorithm() == BluetoothDevice.ENCRYPTION_ALGORITHM_NONE
                        || status.getAlgorithm() == BluetoothDevice.ENCRYPTION_ALGORITHM_UNKNOWN)
                    return -1;
                size = status.getKeySize();
            }
            if (size == 0 && Build.VERSION.SDK_INT < 37) return 0;
            return size >= 7 && size <= 16 ? size : -1;
        }

        @Override public BluetoothRfcomm.Accessory open(BluetoothRfcomm.GuestPort toGuest) throws IOException {
            if (reader != null || keySize() < 0) throw new IOException("Accessory unavailable");
            output = socket.getOutputStream();
            reader = new BluetoothRfcomm.Reader(socket.getInputStream(), toGuest);
            new Thread(reader, "bt-carplay-read").start();
            return this;
        }

        void pump() throws IOException {
            if (reader != null && !closed) reader.pump();
        }

        @Override public void send(byte[] data) throws IOException {
            output.write(data);
            output.flush();
        }

        @Override public synchronized void close() {
            if (closed) return;
            closed = true;
            release(socket);
        }
    }
}
