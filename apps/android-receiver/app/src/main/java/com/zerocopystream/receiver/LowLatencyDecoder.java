package com.zerocopystream.receiver;

import android.media.MediaCodec;
import android.media.MediaFormat;
import android.os.Build;
import android.util.Log;
import android.view.Surface;

import java.io.IOException;
import java.nio.ByteBuffer;

/**
 * Android donanim hizlandirmali dusuk gecikmeli MediaCodec cozucu.
 * Annex-B H.264/HEVC karelerini dogrudan SurfaceView uzerine cizer.
 */
public final class LowLatencyDecoder {

    private static final String TAG = "LowLatencyDecoder";
    private static final long INPUT_TIMEOUT_US = 1_000;

    private final MediaCodec.BufferInfo bufferInfo = new MediaCodec.BufferInfo();
    private MediaCodec codec;
    private String activeMime;
    private int width;
    private int height;

    public synchronized boolean isConfigured() {
        return codec != null;
    }

    public synchronized String getActiveMime() {
        return activeMime;
    }

    public synchronized int getWidth() {
        return width;
    }

    public synchronized int getHeight() {
        return height;
    }

    public synchronized boolean configure(String mime,
                                          Surface surface,
                                          int initialWidth,
                                          int initialHeight,
                                          byte[] csd0,
                                          byte[] csd1) {
        release();
        if (mime == null || surface == null || !surface.isValid()) {
            return false;
        }

        int w = initialWidth > 0 ? initialWidth : 1920;
        int h = initialHeight > 0 ? initialHeight : 1080;

        try {
            MediaFormat format = MediaFormat.createVideoFormat(mime, w, h);
            if (csd0 != null && csd0.length > 0) {
                format.setByteBuffer("csd-0", ByteBuffer.wrap(csd0));
            }
            if (csd1 != null && csd1.length > 0) {
                format.setByteBuffer("csd-1", ByteBuffer.wrap(csd1));
            }
            // Android 11+ (API 30) resmi dusuk gecikme bayragi
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
            }
            // Cozucunun maksimum hizda calismasini iste (dahili tamponlamayi azaltir)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                format.setInteger(MediaFormat.KEY_PRIORITY, 0);
                format.setInteger(MediaFormat.KEY_OPERATING_RATE, Short.MAX_VALUE);
            }
            // Bazi Qualcomm / MediaTek / Amlogic TV cipsetleri icin vendor low-latency ipuclari
            format.setInteger("vendor.qti-ext-dec-low-latency.enable", 1);
            format.setInteger("vendor.low-latency.enable", 1);

            MediaCodec created = MediaCodec.createDecoderByType(mime);
            created.configure(format, surface, null, 0);
            created.start();

            codec = created;
            activeMime = mime;
            width = w;
            height = h;
            Log.i(TAG, "MediaCodec started (lazy): " + created.getName() + " mime=" + mime
                    + " csd0=" + (csd0 != null ? csd0.length : 0)
                    + " csd1=" + (csd1 != null ? csd1.length : 0));
            return true;
        } catch (IOException | IllegalArgumentException | IllegalStateException e) {
            Log.e(TAG, "MediaCodec configure failed for " + mime, e);
            release();
            return false;
        }
    }

    /**
     * Tek bir Annex-B karesini cozucuye besler ve hazir tum cikti karelerini
     * beklemeden Surface'a basar.
     *
     * @return Cozulup Surface'a basilan kare sayisi (0 veya daha fazla)
     */
    public synchronized int decodeFrame(byte[] data, int length, long presentationTimeUs, boolean isKeyFrame) {
        if (codec == null || data == null || length <= 0) {
            return 0;
        }
        try {
            int inIdx = codec.dequeueInputBuffer(INPUT_TIMEOUT_US);
            if (inIdx >= 0) {
                ByteBuffer inBuf = codec.getInputBuffer(inIdx);
                if (inBuf != null) {
                    inBuf.clear();
                    if (length > inBuf.remaining()) {
                        codec.queueInputBuffer(inIdx, 0, 0, presentationTimeUs, 0);
                        Log.w(TAG, "Dropping oversized input frame: " + length + " bytes");
                        return -1;
                    }
                    inBuf.put(data, 0, length);
                    int flags = isKeyFrame ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0;
                    codec.queueInputBuffer(inIdx, 0, length, presentationTimeUs, flags);
                }
            }

            // Birikmis eski kareler varsa atla; yalnizca en guncel kareyi Surface'a bas.
            int latestOutIdx = -1;
            while (true) {
                int outIdx = codec.dequeueOutputBuffer(bufferInfo, 0);
                if (outIdx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                    break;
                } else if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    MediaFormat outFmt = codec.getOutputFormat();
                    if (outFmt.containsKey(MediaFormat.KEY_WIDTH)) {
                        width = outFmt.getInteger(MediaFormat.KEY_WIDTH);
                    }
                    if (outFmt.containsKey(MediaFormat.KEY_HEIGHT)) {
                        height = outFmt.getInteger(MediaFormat.KEY_HEIGHT);
                    }
                    Log.i(TAG, "Output format changed: " + width + "x" + height);
                } else if (outIdx >= 0) {
                    if (latestOutIdx >= 0) {
                        codec.releaseOutputBuffer(latestOutIdx, false);
                    }
                    latestOutIdx = outIdx;
                } else {
                    break;
                }
            }
            if (latestOutIdx >= 0) {
                codec.releaseOutputBuffer(latestOutIdx, true);
                return 1;
            }
            return 0;
        } catch (IllegalStateException e) {
            Log.w(TAG, "MediaCodec decode error: " + e.getMessage());
            return -1;
        }
    }

    public synchronized void flush() {
        if (codec != null) {
            try {
                codec.flush();
            } catch (IllegalStateException ignored) {
            }
        }
    }

    public synchronized void release() {
        if (codec != null) {
            try {
                codec.stop();
            } catch (IllegalStateException ignored) {
            }
            try {
                codec.release();
            } catch (IllegalStateException ignored) {
            }
            codec = null;
            activeMime = null;
        }
    }
}
