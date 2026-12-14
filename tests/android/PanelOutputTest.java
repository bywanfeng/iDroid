// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;

public final class PanelOutputTest {
    private static final int TOUCH = 0x43544449, SENSOR = 0x4E534449, KEY = 0x594B4449;

    private static class Sink extends ByteArrayOutputStream {
        int writes;

        @Override public void write(byte[] b, int off, int len) {
            writes++;
            super.write(b, off, len);
        }

        void check(ByteBuffer expected, int calls) {
            if (writes != calls || !Arrays.equals(toByteArray(), Arrays.copyOf(expected.array(), expected.position())))
                throw new AssertionError("wrong stream: " + size() + " bytes in " + writes + " writes");
        }
    }

    private static ByteBuffer expected() {
        return ByteBuffer.allocate(4096).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static ByteBuffer time(ByteBuffer b, long t) {
        return b.putInt(0x4D544449).putLong(t).putLong(0);
    }

    private static void history() throws Exception {
        PanelOutput q = new PanelOutput();
        Sink out = new Sink();
        q.connect(out);
        ByteBuffer b = expected();
        // Alternate direction, preserve full slot bits, and cross two buffer boundaries.
        for (int i = 1; i <= 32; ++i) {
            long t = 9_000_000_000L + i;
            int slot = 0x80000001;
            float x = (i & 1) == 0 ? .25f : .75f;
            q.sample(t, false, TOUCH, slot, 1, Float.floatToRawIntBits(x), 0);
            time(b, t).putInt(TOUCH).putInt(slot).putInt(1).putFloat(x).putFloat(0);
        }
        q.writeNext();
        q.writeNext();
        q.writeNext();
        out.check(b, 3);
        // A second finger, same timestamp. No extra TIME and no waiting for another move.
        q.sample(9_000_000_032L, false, TOUCH, 2, 2, 0, 0);
        b.putInt(TOUCH).putInt(2).putInt(2).putLong(0);
        q.writeNext();
        out.check(b, 4);
    }

    private static void sensors() throws Exception {
        PanelOutput q = new PanelOutput();
        Sink out = new Sink();
        q.connect(out);
        ByteBuffer b = expected();
        for (int i = 0; i < 8; ++i) {
            q.send(KEY, 12, i, 1, 0);
            b.putInt(KEY).putInt(12).putInt(i).putInt(1).putInt(0);
        }
        // Eight pending records still permit a sample. Copy before the producer reuses its array.
        float[] m = {0, 1, -2, 3, 4, 5, 6, 7, 8, -0f};
        q.deviceMotion(17, m);
        time(b, 17).putInt(0x4D444449);
        for (float v : m) b.putFloat(v);
        b.putInt(0);
        Arrays.fill(m, 0);
        q.deviceMotion(18, m);
        q.sample(19, true, SENSOR, 1, 0, 0, 0);
        // The dropped records must not advance time or displace orientation or touch.
        q.sample(17, false, SENSOR, 2, 0, 0, 0);
        b.putInt(SENSOR).putInt(2).putLong(0).putInt(0);
        q.sample(0, false, TOUCH, 1, 3, 0, 0);
        time(b, 0).putInt(TOUCH).putInt(1).putInt(3).putLong(0);
        q.writeNext();
        out.check(b, 1);
        q.sample(20, true, SENSOR, 1, 0, 0, 0);
        time(b, 20).putInt(SENSOR).putInt(1).putLong(0).putInt(0);
        q.writeNext();
        out.check(b, 2);
    }

    private static void reconnect() throws Exception {
        CountDownLatch writing = new CountDownLatch(1), release = new CountDownLatch(1);
        Sink old = new Sink() {
            @Override public void write(byte[] b, int off, int len) {
                writing.countDown();
                try {
                    if (!release.await(5, TimeUnit.SECONDS)) throw new AssertionError("producer blocked");
                } catch (InterruptedException e) {
                    throw new AssertionError(e);
                }
                super.write(b, off, len);
            }
        };
        Sink fresh = new Sink();
        PanelOutput q = new PanelOutput();
        q.connect(old);
        FutureTask<Void> writer = new FutureTask<>(() -> {
            q.writeNext();
            q.writeNext();
            return null;
        });
        Thread thread = new Thread(writer);
        thread.setDaemon(true);
        thread.start();
        q.sample(42, false, TOUCH, 1, 0, 0, 0);
        if (!writing.await(5, TimeUnit.SECONDS)) throw new AssertionError("writer not woken");
        q.send(KEY, 1, 2, 3, 4);
        q.connect(null);
        q.send(KEY, 1, 2, 3, 4);
        q.connect(fresh);
        q.sample(42, false, TOUCH, 2, 0, 0, 0);
        release.countDown();
        writer.get(5, TimeUnit.SECONDS);
        old.check(time(expected(), 42).putInt(TOUCH).putInt(1).putLong(0).putInt(0), 1);
        fresh.check(time(expected(), 42).putInt(TOUCH).putInt(2).putLong(0).putInt(0), 1);
    }

    private static void brokenWrite() throws Exception {
        PanelOutput q = new PanelOutput();
        Sink next = new Sink();
        CountDownLatch closed = new CountDownLatch(1);
        q.connect(new OutputStream() {
            @Override public void write(int b) throws IOException {
                q.connect(next);
                q.sample(7, false, TOUCH, 2, 0, 0, 0);
                throw new IOException("old connection failed");
            }

            @Override public void close() {
                closed.countDown();
            }
        });
        q.sample(7, false, TOUCH, 1, 0, 0, 0);
        try {
            q.writeNext();
            throw new AssertionError("write succeeded");
        } catch (IOException expected) {
            if (closed.getCount() != 0) throw new AssertionError("old socket open");
        }
        q.writeNext();
        next.check(time(expected(), 7).putInt(TOUCH).putInt(2).putLong(0).putInt(0), 1);
    }

    public static void main(String[] args) throws Exception {
        // Bound a regression where the writer waits for another event to fill a batch.
        FutureTask<Void> tests = new FutureTask<>(() -> {
            history();
            sensors();
            reconnect();
            brokenWrite();
            return null;
        });
        Thread thread = new Thread(tests);
        thread.setDaemon(true);
        thread.start();
        tests.get(15, TimeUnit.SECONDS);
    }
}
