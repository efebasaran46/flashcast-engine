package com.zerocopystream.receiver;

import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;

/**
 * MediaProjection iznini alip ekran yansitmayi foreground service olarak calistirir.
 * Android 10+ (Q) icin foregroundServiceType="mediaProjection" ve startForeground
 * cagrisi getMediaProjection'dan once yapilir (Android 14 gereksinimi).
 */
public final class ScreenCastService extends Service {

    public static final String ACTION_START =
            "com.zerocopystream.receiver.action.START_SCREENCAST";
    public static final String ACTION_STOP =
            "com.zerocopystream.receiver.action.STOP_SCREENCAST";
    public static final String EXTRA_RESULT_CODE = "result_code";
    public static final String EXTRA_RESULT_DATA = "result_data";
    public static final String EXTRA_IP = "target_ip";
    public static final String EXTRA_PORT = "target_port";
    public static final String EXTRA_WIDTH = "width";
    public static final String EXTRA_HEIGHT = "height";
    public static final String EXTRA_BITRATE = "bitrate";
    public static final String EXTRA_FPS = "fps";
    public static final String EXTRA_CODEC = "codec";
    public static final String EXTRA_AUDIO = "audio";

    private static final String CHANNEL_ID = "screencast";
    private static final int NOTIFICATION_ID = 1001;

    public interface Listener {
        void onScreenCastState(boolean running, String message);

        default void onScreenCastStats(double fps, double mbps) {
        }
    }

    private static volatile Listener sListener;
    private static volatile boolean sStreaming;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private MediaProjection projection;
    private ScreenStreamer streamer;
    private int streamGeneration;

    public static void setListener(Listener listener) {
        sListener = listener;
    }

    public static boolean isStreaming() {
        return sStreaming;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent == null || ACTION_STOP.equals(intent.getAction())) {
            stopSelf();
            return START_NOT_STICKY;
        }
        if (!ACTION_START.equals(intent.getAction())) {
            stopSelf();
            return START_NOT_STICKY;
        }

        startForegroundCompat();

        int resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED);
        @SuppressWarnings("deprecation")
        Intent resultData = intent.getParcelableExtra(EXTRA_RESULT_DATA);
        if (resultCode != Activity.RESULT_OK || resultData == null) {
            notifyState(false, "Ekran paylasim izni verilmedi.");
            stopSelf();
            return START_NOT_STICKY;
        }

        MediaProjectionManager manager =
                (MediaProjectionManager) getSystemService(MEDIA_PROJECTION_SERVICE);
        if (manager == null) {
            notifyState(false, "Ekran paylasim servisi kullanilamiyor.");
            stopSelf();
            return START_NOT_STICKY;
        }

        releaseCurrent();

        try {
            projection = manager.getMediaProjection(resultCode, resultData);
        } catch (Exception e) {
            projection = null;
        }
        if (projection == null) {
            notifyState(false, "Ekran paylasimi baslatilamadi.");
            stopSelf();
            return START_NOT_STICKY;
        }

        String ip = intent.getStringExtra(EXTRA_IP);
        int port = intent.getIntExtra(EXTRA_PORT, StreamProtocol.DEFAULT_PORT);
        int width = intent.getIntExtra(EXTRA_WIDTH, 1280);
        int height = intent.getIntExtra(EXTRA_HEIGHT, 720);
        int bitrate = intent.getIntExtra(EXTRA_BITRATE, 6_000_000);
        int fps = intent.getIntExtra(EXTRA_FPS, 60);
        String codec = intent.getStringExtra(EXTRA_CODEC);
        boolean audio = intent.getBooleanExtra(EXTRA_AUDIO, false);

        final int generation = ++streamGeneration;
        streamer = new ScreenStreamer(this, projection, ip, port, width, height, bitrate, fps,
                codec, audio,
                new ScreenStreamer.Listener() {
                    @Override
                    public void onStatus(String message) {
                        mainHandler.post(() -> {
                            if (generation == streamGeneration && sStreaming) {
                                notifyState(true, message);
                            }
                        });
                    }

                    @Override
                    public void onError(String message) {
                        mainHandler.post(() -> {
                            if (generation != streamGeneration) {
                                return;
                            }
                            notifyState(false, message);
                            stopSelf();
                        });
                    }

                    @Override
                    public void onStats(double fps, double mbps) {
                        mainHandler.post(() -> {
                            if (generation != streamGeneration || !sStreaming) {
                                return;
                            }
                            Listener listener = sListener;
                            if (listener != null) {
                                listener.onScreenCastStats(fps, mbps);
                            }
                        });
                    }

                    @Override
                    public void onStopped() {
                        mainHandler.post(() -> {
                            if (generation != streamGeneration) {
                                return;
                            }
                            notifyState(false, "Ekran yansitma durduruldu.");
                            stopSelf();
                        });
                    }
                });
        sStreaming = true;
        notifyState(true, "Ekran yansitma baslatildi: " + ip + ":" + port);
        streamer.start();
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        boolean wasStreaming = sStreaming;
        releaseCurrent();
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            stopForeground(STOP_FOREGROUND_REMOVE);
        } else {
            stopForeground(true);
        }
        notifyState(false, wasStreaming ? "Yayin durduruldu." : null);
        super.onDestroy();
    }

    private void releaseCurrent() {
        streamGeneration++;
        if (streamer != null) {
            ScreenStreamer old = streamer;
            streamer = null;
            old.stop();
        }
        if (projection != null) {
            try {
                projection.stop();
            } catch (Exception ignored) {
            }
            projection = null;
        }
        sStreaming = false;
    }

    private void notifyState(boolean running, String message) {
        sStreaming = running;
        mainHandler.post(() -> {
            Listener listener = sListener;
            if (listener != null) {
                listener.onScreenCastState(running, message);
            }
        });
    }

    private void startForegroundCompat() {
        Notification notification = buildNotification();
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(NOTIFICATION_ID, notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION);
        } else {
            startForeground(NOTIFICATION_ID, notification);
        }
    }

    private Notification buildNotification() {
        Intent openIntent = new Intent(this, MainActivity.class);
        openIntent.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        int pendingFlags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            pendingFlags |= PendingIntent.FLAG_IMMUTABLE;
        }
        PendingIntent contentIntent = PendingIntent.getActivity(this, 0, openIntent, pendingFlags);
        Notification.Builder builder;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            builder = new Notification.Builder(this, CHANNEL_ID);
        } else {
            builder = new Notification.Builder(this);
        }
        return builder
                .setSmallIcon(R.drawable.ic_flashcast)
                .setContentTitle("FlashCast")
                .setContentText("Ekran yansitiliyor")
                .setOngoing(true)
                .setContentIntent(contentIntent)
                .build();
    }

    @Override
    public void onCreate() {
        super.onCreate();
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            NotificationChannel channel = new NotificationChannel(CHANNEL_ID,
                    "Ekran Yansitma", NotificationManager.IMPORTANCE_LOW);
            channel.setDescription("Ekran yansitma bildirimi");
            NotificationManager manager = getSystemService(NotificationManager.class);
            if (manager != null) {
                manager.createNotificationChannel(channel);
            }
        }
    }
}
