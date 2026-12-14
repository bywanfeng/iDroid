// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayDeque;

/**
 * Single writer for the panel's input stream (kernel/hostlink.h). A timestamp and
 * the sample it describes always enter the queue together. Append to a pending
 * write if possible, but never wait for another sample before starting a write.
 */
final class PanelOutput {
    private static final int TIME = 0x4D544449;  // 'IDTM'
    private static final int DEVICE_MOTION = 0x4D444449;  // 'IDDM'

    private static final class Batch {
        final ByteBuffer data = ByteBuffer.allocate(512).order(ByteOrder.LITTLE_ENDIAN);
        int records;
    }

    private final ArrayDeque<Batch> pending = new ArrayDeque<>();
    // Reuse a burst of up to four writes without retaining a large backlog.
    private final ArrayDeque<Batch> spares = new ArrayDeque<>(4);
    private OutputStream output;
    private long time;
    private int queuedRecords;  // Count wire records, not writes, for sensor backpressure.

    synchronized void connect(OutputStream stream) {
        pending.clear();
        queuedRecords = 0;
        time = 0;
        output = stream;
    }

    // Called with the monitor held. Reserve space for both records before appending either.
    private ByteBuffer reserve(long nanos, int bytes) {
        boolean stamp = nanos != time;
        Batch batch = pending.peekLast();
        if (batch == null || batch.data.remaining() < bytes + (stamp ? 20 : 0)) {
            batch = spares.pollLast();
            if (batch == null) batch = new Batch();
            pending.addLast(batch);
            if (pending.size() == 1) notify();
        }
        if (stamp) {
            batch.data.putInt(TIME).putLong(nanos).putLong(0);
            time = nanos;
        }
        int records = stamp ? 2 : 1;
        queuedRecords += records;
        batch.records += records;
        return batch.data;
    }

    synchronized void send(int magic, int a, int b, int c, int d) {
        sample(time, false, magic, a, b, c, d);
    }

    synchronized void sample(long nanos, boolean droppable, int magic, int a, int b, int c, int d) {
        if (output == null || (droppable && queuedRecords > 8)) return;
        reserve(nanos, 20).putInt(magic).putInt(a).putInt(b).putInt(c).putInt(d);
    }

    synchronized void deviceMotion(long nanos, float[] motion) {
        if (output == null || queuedRecords > 8) return;
        if (motion.length != 10) throw new IllegalArgumentException("expected 10 motion values");
        ByteBuffer b = reserve(nanos, 48).putInt(DEVICE_MOTION);
        for (float v : motion) b.putFloat(v);
        b.putInt(0);
    }

    void writeNext() throws InterruptedException, IOException {
        Batch batch;
        OutputStream stream;
        synchronized (this) {
            while (pending.isEmpty()) wait();
            batch = pending.removeFirst();
            queuedRecords -= batch.records;
            stream = output;
        }
        // The writer owns this buffer until write returns. Never hold up input
        // producers on socket I/O or forward an old batch to a new connection.
        try {
            stream.write(batch.data.array(), 0, batch.data.position());
            stream.flush();
        } catch (IOException e) {
            // A partial record would desynchronize the wire stream. Closing this
            // socket wakes the reader for reconnect, even if no input is arriving.
            synchronized (this) {
                if (output == stream) connect(null);
            }
            try { stream.close(); } catch (IOException ignored) { }
            throw e;
        } finally {
            batch.data.clear();
            batch.records = 0;
            synchronized (this) {
                if (spares.size() < 4) spares.addLast(batch);
            }
        }
    }
}
