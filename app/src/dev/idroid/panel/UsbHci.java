// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbEndpoint;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import android.hardware.usb.UsbRequest;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.widget.Toast;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.util.UUID;
import java.util.concurrent.TimeoutException;

/** One user-authorized external USB HCI adapter. Never detach a kernel driver or power off Android Bluetooth. */
final class UsbHci {
    static final String KEY = "guestUsbHci";
    private static UsbHci active;
    private final UsbDevice device;
    private final UsbInterface hci;
    private final UsbEndpoint events, input, output;
    private final String name = "idroid-hci-" + UUID.randomUUID();
    private UsbDeviceConnection usb;
    private LocalServerSocket server;
    private volatile LocalSocket client;
    private volatile boolean stopped;

    private UsbHci(UsbDevice d, UsbInterface iface, UsbEndpoint e, UsbEndpoint in, UsbEndpoint out) {
        device = d;
        hci = iface;
        events = e;
        input = in;
        output = out;
    }

    private static UsbHci find(UsbManager manager) {
        if (manager == null) return null;
        UsbHci found = null;
        for (UsbDevice device : manager.getDeviceList().values()) {
            for (int i = 0; i < device.getInterfaceCount(); ++i) {
                UsbInterface iface = device.getInterface(i);
                if (iface.getInterfaceClass() != 0xe0 || iface.getInterfaceSubclass() != 1
                        || iface.getInterfaceProtocol() != 1 || iface.getAlternateSetting() != 0
                        || iface.getId() != 0) continue;
                UsbEndpoint event = null, in = null, out = null;
                for (int j = 0; j < iface.getEndpointCount(); ++j) {
                    UsbEndpoint e = iface.getEndpoint(j);
                    boolean rx = e.getDirection() == UsbConstants.USB_DIR_IN;
                    if (rx && e.getType() == UsbConstants.USB_ENDPOINT_XFER_INT) event = e;
                    if (e.getType() == UsbConstants.USB_ENDPOINT_XFER_BULK) {
                        if (rx) in = e;
                        else out = e;
                    }
                }
                if (event == null || in == null || out == null) continue;
                if (found != null) return null; // never pick between controllers
                found = new UsbHci(device, iface, event, in, out);
            }
        }
        return found;
    }

    static void permission(Activity a) {
        UsbManager manager = a.getSystemService(UsbManager.class);
        try {
            UsbHci selected = find(manager);
            if (selected != null) {
                Intent intent = new Intent("dev.idroid.panel.HCI_PERMISSION").setPackage(a.getPackageName());
                manager.requestPermission(selected.device, PendingIntent.getBroadcast(a, 0, intent,
                        PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT));
                return;
            }
        } catch (RuntimeException ignored) {}
        Toast.makeText(a, R.string.hci_missing, Toast.LENGTH_LONG).show();
    }

    static synchronized void start(Context context, java.util.List<String> args) {
        stop();
        if (!context.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(KEY, false)
                || args.contains("--bt-h4")) return;
        UsbHci selected = null;
        try {
            UsbManager manager = context.getSystemService(UsbManager.class);
            selected = find(manager);
            if (selected == null || !manager.hasPermission(selected.device)) throw new IOException();
            selected.open(manager);
            active = selected;
            args.add("--bt-h4");
            args.add(selected.name);
        } catch (IOException | RuntimeException e) {
            if (selected != null) selected.close();
            android.util.Log.w("iDroid", "USB Bluetooth unavailable, starting without HCI");
        }
    }

    static synchronized void stop() {
        if (active != null) active.close();
        active = null;
    }

    private synchronized void close() {
        if (stopped) return;
        stopped = true;
        LocalSocket current = client;
        if (current != null) {
            try { current.shutdownInput(); } catch (IOException ignored) { }
            try { current.shutdownOutput(); } catch (IOException ignored) { }
            try { current.close(); } catch (IOException ignored) { }
        }
        if (server != null) {
            try { android.system.Os.shutdown(server.getFileDescriptor(), android.system.OsConstants.SHUT_RDWR); }
            catch (android.system.ErrnoException ignored) { }
            try { server.close(); } catch (IOException ignored) { }
        }
        if (usb != null) usb.close();
    }

    private void command(byte[] data, int n) throws IOException {
        if (usb.controlTransfer(0x20, 0, 0, 0, data, n, 1000) != n) throw new IOException();
    }

    private UsbRequest post(UsbEndpoint ep, ByteBuffer buffer) throws IOException {
        UsbRequest req = new UsbRequest();
        if (!req.initialize(usb, ep) || !req.queue(buffer)) {
            req.close();
            throw new IOException();
        }
        return req;
    }

    private void open(UsbManager manager) throws IOException {
        usb = manager.openDevice(device);
        if (usb == null || !usb.claimInterface(hci, false)) throw new IOException();
        // Read BD_ADDR on a dedicated adapter before publishing its device-tree node.
        ByteBuffer response = ByteBuffer.allocate(260);
        byte[] address = new byte[6];
        UsbRequest event = post(events, response);
        try {
            command(new byte[]{9, 16, 0}, 3);
            while (true) {
                int previous = response.position();
                if (usb.requestWait(1000) != event || response.position() == previous) throw new IOException();
                if (response.position() >= 12) break;
                if (!event.queue(response)) throw new IOException();
            }
            if (response.get(0) != 14 || response.get(1) != 10 || response.get(3) != 9 ||
                    response.get(4) != 16 || response.get(5) != 0) throw new IOException();
            for (int i = 0; i < 6; ++i) address[i] = response.get(11 - i);
        } catch (TimeoutException timeout) { throw new IOException(timeout); }
        finally { event.cancel(); event.close(); }
        server = new LocalServerSocket(name);
        new Thread(() -> serve(address), "USB HCI").start();
    }

    private void serve(byte[] address) {
        try {
            while (!stopped) {
                try (LocalSocket peer = server.accept()) {
                    client = peer;
                    if (stopped || peer.getPeerCredentials().getUid() != android.os.Process.myUid()) continue;
                    peer.setSoTimeout(1500);
                    int op = peer.getInputStream().read();
                    if (op != 0 && op != 1) continue;
                    peer.getOutputStream().write(address);
                    if (op == 0) continue;
                    peer.setSoTimeout(0);
                    session(peer);
                } finally { client = null; }
            }
        } catch (IOException | RuntimeException e) {
            if (!stopped) android.util.Log.w("iDroid", "USB HCI link ended");
        } finally { close(); }
    }

    private void session(LocalSocket peer) throws IOException {
        DataInputStream stream = new DataInputStream(peer.getInputStream());
        OutputStream replies = peer.getOutputStream();
        Thread reader = new Thread(() -> receive(peer, replies), "USB HCI RX");
        reader.start();
        try {
            byte[] payload = new byte[HciFrames.MAX];
            for (int kind; !stopped && (kind = stream.read()) >= 0;) {
                int n = HciFrames.read(stream, kind, payload);
                if (kind == 1) {
                    // Controller-specific opcodes are unsafe to forward across chip families.
                    if ((payload[1] & 0xfc) == 0xfc) {
                        synchronized (replies) {
                            replies.write(new byte[]{4, 14, 4, 1, payload[0], payload[1], 1});
                        }
                    } else command(payload, n);
                } else if (usb.bulkTransfer(output, payload, n, 1000) != n) throw new IOException();
            }
        } finally {
            client = null;
            try { reader.join(1500); }
            catch (InterruptedException e) { Thread.currentThread().interrupt(); throw new IOException(e); }
            if (reader.isAlive()) throw new IOException();
        }
    }

    private void receive(LocalSocket peer, OutputStream stream) {
        ByteBuffer ev = ByteBuffer.allocate(260), acl = ByteBuffer.allocate(HciFrames.MAX);
        HciFrames.Receiver eventFrames = new HciFrames.Receiver(4), aclFrames = new HciFrames.Receiver(2);
        UsbRequest event = null, data = null;
        try {
            event = post(events, ev);
            data = post(input, acl);
            while (client == peer && !stopped) {
                UsbRequest request;
                try { request = usb.requestWait(1000); }
                catch (TimeoutException timeout) { continue; }
                if (request != event && request != data) throw new IOException();
                ByteBuffer buffer = request == event ? ev : acl;
                if (buffer.position() == 0) throw new IOException();
                (request == event ? eventFrames : aclFrames).feed(buffer.array(), buffer.position(), stream);
                buffer.clear();
                if (!request.queue(buffer)) throw new IOException();
            }
        } catch (IOException | RuntimeException e) {
            try { peer.close(); } catch (IOException ignored) {}
        } finally {
            if (event != null) { event.cancel(); event.close(); }
            if (data != null) { data.cancel(); data.close(); }
        }
    }
}
