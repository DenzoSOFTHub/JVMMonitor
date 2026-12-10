package it.denzosoft.jvmmonitor.protocol;

import java.io.IOException;
import java.io.InputStream;

public class ProtocolDecoder {

    /**
     * Largest payload accepted by the collector. Agents normally stay below
     * ProtocolConstants.MAX_PAYLOAD, but larger payloads are accepted up to this limit.
     * Anything larger is read and discarded so the stream stays in sync.
     */
    public static final int MAX_ACCEPTED_PAYLOAD = 4 * 1024 * 1024;

    private final InputStream in;
    private boolean oversizeLogged;
    private int skippedMessages;
    private final byte[] headerBuf = new byte[ProtocolConstants.HEADER_SIZE];

    public ProtocolDecoder(InputStream in) {
        this.in = in;
    }

    public EventMessage readMessage() throws IOException {
        while (true) {
            EventMessage msg = readOneMessage();
            if (msg != null) return msg;
        }
    }

    /** Number of oversized messages discarded so far. */
    public int getSkippedMessageCount() {
        return skippedMessages;
    }

    /** Reads one message; returns null if an oversized message was discarded. */
    private EventMessage readOneMessage() throws IOException {
        readFully(headerBuf, 0, ProtocolConstants.HEADER_SIZE);

        int magic = readInt(headerBuf, 0);
        if (magic != ProtocolConstants.MAGIC) {
            throw new IOException("Invalid magic: 0x" + Integer.toHexString(magic));
        }

        int version = headerBuf[4] & 0xFF;
        if (version != ProtocolConstants.VERSION) {
            throw new IOException("Unsupported protocol version: " + version);
        }

        int msgType = headerBuf[5] & 0xFF;
        int payloadLen = readInt(headerBuf, 6);

        if (payloadLen < 0) {
            /* Length beyond 2 GB: the stream cannot be trusted any more */
            throw new IOException("Invalid payload length: " + (payloadLen & 0xFFFFFFFFL));
        }
        if (payloadLen > MAX_ACCEPTED_PAYLOAD) {
            skipFully(payloadLen);
            skippedMessages++;
            if (!oversizeLogged) {
                oversizeLogged = true;
                System.err.println("[JVMMonitor] Discarded oversized message (type 0x"
                        + Integer.toHexString(msgType) + ", " + payloadLen
                        + " bytes, limit " + MAX_ACCEPTED_PAYLOAD + "); further ones are discarded silently");
            }
            return null;
        }

        byte[] payload;
        if (payloadLen > 0) {
            payload = new byte[payloadLen];
            readFully(payload, 0, payloadLen);
        } else {
            payload = new byte[0];
        }

        MessageType type = MessageType.fromCode(msgType);
        return new EventMessage(type, payload);
    }

    private void skipFully(int len) throws IOException {
        byte[] buf = new byte[8192];
        int remaining = len;
        while (remaining > 0) {
            int read = in.read(buf, 0, Math.min(buf.length, remaining));
            if (read < 0) {
                throw new IOException("Unexpected end of stream");
            }
            remaining -= read;
        }
    }

    private void readFully(byte[] buf, int off, int len) throws IOException {
        int remaining = len;
        while (remaining > 0) {
            int read = in.read(buf, off, remaining);
            if (read < 0) {
                throw new IOException("Unexpected end of stream");
            }
            off += read;
            remaining -= read;
        }
    }

    private static int readInt(byte[] buf, int off) {
        return ((buf[off] & 0xFF) << 24)
             | ((buf[off + 1] & 0xFF) << 16)
             | ((buf[off + 2] & 0xFF) << 8)
             | (buf[off + 3] & 0xFF);
    }
}
