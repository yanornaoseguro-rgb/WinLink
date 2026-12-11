package com.winlator.link;

import java.nio.ByteBuffer;

public final class MediaEncoder implements AutoCloseable {
    static {
        System.loadLibrary("media_encoder_jni");
    }

    public static final int CODEC_H264 = 0;
    public static final int CODEC_H265 = 1;

    private long handle;

    public MediaEncoder(int codec, int width, int height, int fps, int bitrateKbps,
                        int iFrameSeconds, boolean bgra) {
        handle = nativeCreate(codec, width, height, fps, bitrateKbps, iFrameSeconds, bgra);
        if (handle == 0) throw new IllegalStateException("Falha ao criar o encoder de hardware");
    }

    /** Frame RGBA/BGRA 8888 em ByteBuffer direto; strideBytes >= width * 4. */
    public synchronized boolean submitFrame(ByteBuffer frame, int strideBytes) {
        return handle != 0 && nativeSubmitFrame(handle, frame, strideBytes);
    }

    public synchronized void requestKeyframe() {
        if (handle != 0) nativeRequestKeyframe(handle);
    }

    public synchronized void setBitrate(int kbps) {
        if (handle != 0) nativeSetBitrate(handle, kbps);
    }

    @Override
    public synchronized void close() {
        if (handle != 0) {
            nativeDestroy(handle);
            handle = 0;
        }
    }

    private static native long nativeCreate(int codec, int width, int height, int fps,
                                            int bitrateKbps, int iFrameSeconds, boolean bgra);
    private static native boolean nativeSubmitFrame(long handle, ByteBuffer frame, int strideBytes);
    private static native void nativeRequestKeyframe(long handle);
    private static native void nativeSetBitrate(long handle, int kbps);
    private static native void nativeDestroy(long handle);
}