// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.*;
import java.util.Arrays;

public final class HciFramesTest {
    private static void reject(byte... data) throws IOException {
        DataInputStream in = new DataInputStream(new ByteArrayInputStream(data));
        try {
            HciFrames.read(in, in.read(), new byte[HciFrames.MAX]);
            throw new AssertionError("unexpected H4 success");
        } catch (IOException expected) { }
    }

    public static void main(String[] args) throws IOException {
        byte[] payload = new byte[HciFrames.MAX];
        byte[] commands = {1, 3, 12, 0, 2, 42, 0, 2, 0, 11, 12};
        DataInputStream in = new DataInputStream(new ByteArrayInputStream(commands));
        assert HciFrames.read(in, in.read(), payload) == 3 && payload[1] == 12;
        assert HciFrames.read(in, in.read(), payload) == 6 && payload[5] == 12;
        assert in.read() == -1;
        reject(new byte[]{1, 3, 12, 1});
        reject(new byte[]{3});
        reject(new byte[]{2, 0, 0, -1, -1});
        byte[] events = {14, 4, 1, 3, 12, 0, 15, 0};
        for (int split = 0; split <= events.length; ++split) {
            HciFrames.Receiver rx = new HciFrames.Receiver(4);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            rx.feed(events, split, out);
            rx.feed(Arrays.copyOfRange(events, split, events.length), events.length - split, out);
            assert Arrays.equals(out.toByteArray(), new byte[]{4, 14, 4, 1, 3, 12, 0, 4, 15, 0});
        }
        HciFrames.Receiver acl = new HciFrames.Receiver(2);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] bytes = new byte[260];
        bytes[3] = 1;
        for (byte b : bytes) acl.feed(new byte[]{b}, 1, out);
        assert out.size() == 261 && out.toByteArray()[0] == 2;
        try {
            acl.feed(new byte[]{0, 0, -1, -1}, 4, out);
            throw new AssertionError("oversized ACL");
        } catch (IOException expected) { }
    }
}
