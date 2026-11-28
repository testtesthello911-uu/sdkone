package com.softstudio.sdkone;

import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Range;
import android.util.Size;

import java.nio.ByteBuffer;
import java.util.Collections;

/**
 * Camera2 capture helper for SoftStudio video calling.
 *
 * Opens the camera, captures YUV_420_888 frames, converts them to
 * packed I420 (the only format the VP8/VP9 encoders take) and pushes
 * them into the video core with {@link SoftStudio#videoPushFrame}.
 * Camera video only — this is NOT screen share (dropped by the user
 * 2026-11-22; no screen-capture module exists in the AAR).
 *
 * Typical use (after the call is established with video):
 * <pre>
 *   VideoCamera cam = new VideoCamera();
 *   cam.setCall(callHandle);              // the active call (0 = none)
 *   cam.open(context, 640, 480, 15);              // back camera
 *   // ... frames flow while the call has video ...
 *   cam.close();                                  // on call end
 * </pre>
 * The app must hold the CAMERA permission (and request it at runtime)
 * before calling open() — a missing permission throws
 * SecurityException from openCamera, it is NOT swallowed here.
 * Frames pushed while no call is set are dropped (counted in
 * {@link #getFramesDropped}); open() does not need a call to exist.
 * All camera work runs on one background thread owned by this class.
 */
public final class VideoCamera {
    private HandlerThread thread;
    private Handler handler;
    private CameraDevice camera;
    private CameraCaptureSession session;
    private CameraCharacteristics characteristics;
    private ImageReader reader;
    private byte[] i420;
    private int width;
    private int height;
    private int fps;
    private long framesReceived;
    private long framesPushed;
    private long framesDropped;
    private volatile long callHandle;   /* 0 = no call: frames dropped */
    private volatile boolean open;

    /** The call the frames belong to (the medut_call_handle_t from
     *  Call.invite / the INCOMING_CALL event).  Set to 0 to stop
     *  pushing without closing the camera. */
    public void setCall(long callHandle) {
        this.callHandle = callHandle;
    }

    public long getCall() {
        return callHandle;
    }

    /** Back camera if cameraId is null, else the given camera id. */
    public void open(Context context, int wantW, int wantH, int wantFps) throws CameraAccessException {
        open(context, null, wantW, wantH, wantFps);
    }

    public synchronized void open(Context context, String cameraId, int wantW, int wantH, int wantFps) throws CameraAccessException {
        if (open) close();
        if (wantW < 176 || wantW > 1920 || wantH < 144 || wantH > 1080)
            throw new IllegalArgumentException("size out of range: " + wantW + "x" + wantH);
        if (wantFps < 5 || wantFps > 30)
            throw new IllegalArgumentException("fps out of range: " + wantFps);
        CameraManager mgr = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
        if (mgr == null) throw new CameraAccessException(CameraAccessException.CAMERA_ERROR, "no camera service");
        if (cameraId == null) {
            for (String id : mgr.getCameraIdList()) {
                Integer facing = mgr.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
                if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) {
                    cameraId = id;
                    break;
                }
            }
            if (cameraId == null) {
                String[] ids = mgr.getCameraIdList();
                if (ids.length == 0) throw new CameraAccessException(CameraAccessException.CAMERA_ERROR, "no camera");
                cameraId = ids[0];
            }
        }
        CameraCharacteristics chars = mgr.getCameraCharacteristics(cameraId);
        characteristics = chars;
        StreamConfigurationMap map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        if (map == null) throw new CameraAccessException(CameraAccessException.CAMERA_ERROR, "no stream config");
        Size[] sizes = map.getOutputSizes(ImageFormat.YUV_420_888);
        if (sizes == null || sizes.length == 0)
            throw new CameraAccessException(CameraAccessException.CAMERA_ERROR, "no YUV_420_888 output");
        Size chosen = chooseSize(sizes, wantW, wantH);
        // I420 needs even dimensions; the encoder rejects odd sizes.
        width = chosen.getWidth() & ~1;
        height = chosen.getHeight() & ~1;
        if (width < 16 || height < 16)
            throw new CameraAccessException(CameraAccessException.CAMERA_ERROR, "chosen size too small: " + width + "x" + height);
        fps = wantFps;
        i420 = new byte[width * height * 3 / 2];
        thread = new HandlerThread("baresip-video-camera");
        thread.start();
        handler = new Handler(thread.getLooper());
        reader = ImageReader.newInstance(width, height, ImageFormat.YUV_420_888, 3);
        reader.setOnImageAvailableListener(new ImageReader.OnImageAvailableListener() {
            @Override
            public void onImageAvailable(ImageReader r) {
                Image img = r.acquireLatestImage();
                if (img != null) {
                    try {
                        onFrame(img);
                    } finally {
                        img.close();
                    }
                }
            }
        }, handler);
        final String id = cameraId;
        mgr.openCamera(id, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice c) {
                camera = c;
                try {
                    startSession();
                } catch (CameraAccessException e) {
                    // Session start failed; close so the app can retry.
                    close();
                }
            }

            @Override
            public void onDisconnected(CameraDevice c) {
                close();
            }

            @Override
            public void onError(CameraDevice c, int error) {
                close();
            }
        }, handler);
        open = true;
    }

    private void startSession() throws CameraAccessException {
        if (camera == null || reader == null) return;
        camera.createCaptureSession(Collections.singletonList(reader.getSurface()),
                new CameraCaptureSession.StateCallback() {
                    @Override
                    public void onConfigured(CameraCaptureSession s) {
                        session = s;
                        try {
                            CaptureRequest.Builder b = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                            b.addTarget(reader.getSurface());
                            b.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO);
                            Range<Integer>[] ranges = cameraCharacteristicsFpsRanges();
                            if (ranges != null) {
                                Range<Integer> best = null;
                                for (Range<Integer> r : ranges) {
                                    if (r.getLower() <= fps && fps <= r.getUpper()) {
                                        best = r;
                                        break;
                                    }
                                }
                                if (best != null)
                                    b.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, best);
                            }
                            session.setRepeatingRequest(b.build(), null, handler);
                        } catch (CameraAccessException e) {
                            close();
                        }
                    }

                    @Override
                    public void onConfigureFailed(CameraCaptureSession s) {
                        close();
                    }
                }, handler);
    }

    private Range<Integer>[] cameraCharacteristicsFpsRanges() {
        if (characteristics == null) return null;
        return characteristics.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
    }

    /** Closest supported size to the request (exact match preferred). */
    private static Size chooseSize(Size[] sizes, int wantW, int wantH) {
        Size best = sizes[0];
        long bestScore = Long.MAX_VALUE;
        for (Size s : sizes) {
            if (s.getWidth() == wantW && s.getHeight() == wantH) return s;
            long score = Math.abs((long) s.getWidth() - wantW) * 1000L
                    + Math.abs((long) s.getHeight() - wantH);
            // Prefer not going above the request (keeps the bitrate sane).
            if (s.getWidth() > wantW || s.getHeight() > wantH) score += 100000L;
            if (score < bestScore) {
                bestScore = score;
                best = s;
            }
        }
        return best;
    }

    /** YUV_420_888 -> packed I420, stride- and pixel-stride-safe. */
    private void onFrame(Image img) {
        framesReceived++;
        Image.Plane[] planes = img.getPlanes();
        if (planes.length < 3) {
            framesDropped++;
            return;
        }
        // Y plane: row stride may exceed width.
        copyPlane(planes[0].getBuffer(), planes[0].getRowStride(), 1,
                i420, 0, width, height);
        // U/V planes: row stride may exceed width/2, pixel stride 1 or 2.
        int w2 = width / 2, h2 = height / 2;
        copyPlane(planes[1].getBuffer(), planes[1].getRowStride(), planes[1].getPixelStride(),
                i420, width * height, w2, h2);
        copyPlane(planes[2].getBuffer(), planes[2].getRowStride(), planes[2].getPixelStride(),
                i420, width * height + w2 * h2, w2, h2);
        // Image timestamp is monotonic nanoseconds, same clock as
        // System.nanoTime(); the core wants VIDEO_TIMEBASE (us).
        long tsUs = img.getTimestamp() / 1000;
        long call = callHandle;
        if (call == 0) {
            framesDropped++;
            return;
        }
        if (SoftStudio.videoPushFrame(call, i420, width, height, tsUs))
            framesPushed++;
        else
            framesDropped++;
    }

    /** Copies one plane, honouring row stride and pixel stride. */
    private static void copyPlane(ByteBuffer src, int rowStride, int pixelStride,
                                  byte[] dst, int dstOff, int w, int h) {
        if (pixelStride == 1 && rowStride == w) {
            src.get(dst, dstOff, w * h);
            return;
        }
        for (int y = 0; y < h; y++) {
            int rowStart = y * rowStride;
            if (pixelStride == 1) {
                src.position(rowStart);
                src.get(dst, dstOff + y * w, w);
            } else {
                for (int x = 0; x < w; x++)
                    dst[dstOff + y * w + x] = src.get(rowStart + x * pixelStride);
            }
        }
    }

    public synchronized void close() {
        open = false;
        if (session != null) {
            try {
                session.close();
            } catch (Exception ignored) {
            }
            session = null;
        }
        if (camera != null) {
            try {
                camera.close();
            } catch (Exception ignored) {
            }
            camera = null;
        }
        characteristics = null;
        if (reader != null) {
            try {
                reader.close();
            } catch (Exception ignored) {
            }
            reader = null;
        }
        if (thread != null) {
            thread.quitSafely();
            thread = null;
            handler = null;
        }
    }

    public boolean isOpen() {
        return open;
    }

    /** Actual capture size in use (may differ from the request). */
    public int getWidth() {
        return width;
    }

    public int getHeight() {
        return height;
    }

    public int getFps() {
        return fps;
    }

    public long getFramesReceived() {
        return framesReceived;
    }

    public long getFramesPushed() {
        return framesPushed;
    }

    public long getFramesDropped() {
        return framesDropped;
    }
}
