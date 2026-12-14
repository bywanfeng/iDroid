// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;

/** Bluetooth Core, Vol 4, parts A and B. H4 adds a type byte that USB conveys by endpoint. */
final class HciFrames {
    static final int MAX = 8192;

    static int read(DataInputStream in, int kind, byte[] data) throws IOException {
        if (kind != 1 && kind != 2) throw new IOException("unsupported HCI transport");
        int header = kind == 1 ? 3 : 4;
        in.readFully(data, 0, header);
        int n = header + (data[2] & 255) + (kind == 2 ? (data[3] & 255) << 8 : 0);
        if (n > data.length) throw new IOException("oversized HCI packet");
        in.readFully(data, header, n - header);
        return n;
    }

    // Reassemble an event or ACL stream independently, including split USB completions.
    static final class Receiver {
        private final byte[] packet = new byte[MAX + 1];
        private final int header;
        private int used = 1, need;

        Receiver(int kind) {
            if (kind != 2 && kind != 4) throw new IllegalArgumentException();
            packet[0] = (byte) kind;
            header = need = kind == 2 ? 5 : 3;
        }

        void feed(byte[] data, int length, OutputStream out) throws IOException {
            for (int offset = 0; offset < length;) {
                int take = Math.min(need - used, length - offset);
                System.arraycopy(data, offset, packet, used, take);
                offset += take;
                used += take;
                if (used == header) {
                    need = header + (header == 3 ? packet[2] & 255 :
                            (packet[3] & 255) + ((packet[4] & 255) << 8));
                    if (need > packet.length) throw new IOException("oversized controller packet");
                }
                if (used == need) {
                    synchronized (out) { out.write(packet, 0, used); }
                    used = 1;
                    need = header;
                }
            }
        }
    }
}
