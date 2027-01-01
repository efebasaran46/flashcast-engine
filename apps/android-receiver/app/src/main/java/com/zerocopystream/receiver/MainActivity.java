package com.zerocopystream.receiver;

import android.app.Activity;
import android.os.Build;
import android.os.Bundle;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.TextView;

import java.util.Locale;

/**
 * Tam ekran SurfaceView uzerinde sifir gecikmeli UDP video izleyici.
 * - Telefon: Ekrana dokununca kose bilgi barini (HUD) goster/gizle.
 * - Android TV: Kumanda OK / DPAD_CENTER / MENU tuslariyla HUD goster/gizle.
 */
public final class MainActivity extends Activity implements SurfaceHolder.Callback, UdpStreamReceiver.StatsListener {

    private SurfaceView surfaceView;
    private TextView hudText;
    private UdpStreamReceiver receiver;
    private boolean hudVisible = true;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(R.layout.activity_main);
        enterImmersiveMode();

        surfaceView = findViewById(R.id.video_surface);
        hudText = findViewById(R.id.hud_text);

        surfaceView.getHolder().addCallback(this);

        String deviceName = Build.MANUFACTURER + " " + Build.MODEL;
        receiver = new UdpStreamReceiver(StreamProtocol.DEFAULT_PORT, deviceName, this);
        hudText.setText(String.format(Locale.US,
                "ZeroCopyReceiver :%d | Yayin bekleniyor...",
                StreamProtocol.DEFAULT_PORT));
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (receiver != null) {
            receiver.start();
        }
    }

    @Override
    protected void onStop() {
        if (receiver != null) {
            receiver.stop();
        }
        super.onStop();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            enterImmersiveMode();
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (event.getAction() == MotionEvent.ACTION_UP) {
            toggleHud();
            return true;
        }
        return super.onTouchEvent(event);
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_DPAD_CENTER
                || keyCode == KeyEvent.KEYCODE_ENTER
                || keyCode == KeyEvent.KEYCODE_MENU
                || keyCode == KeyEvent.KEYCODE_INFO) {
            toggleHud();
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    private void toggleHud() {
        hudVisible = !hudVisible;
        hudText.setVisibility(hudVisible ? View.VISIBLE : View.GONE);
    }

    @SuppressWarnings("deprecation")
    private void enterImmersiveMode() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            WindowInsetsController ctrl = getWindow().getInsetsController();
            if (ctrl != null) {
                ctrl.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                ctrl.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            View decor = getWindow().getDecorView();
            decor.setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                            | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
        }
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        if (receiver != null) {
            receiver.setSurface(holder.getSurface());
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        if (receiver != null) {
            receiver.setSurface(holder.getSurface());
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        if (receiver != null) {
            receiver.setSurface(null);
        }
    }

    @Override
    public void onStats(UdpStreamReceiver.Stats stats) {
        final String text = String.format(
                Locale.US,
                "%dx%d %s | %.1f FPS | %.2f ms | %.1f Mbps | pkt:%d drop:%d disc:%d",
                stats.width,
                stats.height,
                stats.codec,
                stats.fps,
                stats.decodeLatencyMs,
                stats.bandwidthMbps,
                stats.packetsReceived,
                stats.framesDropped,
                stats.discoveryReplies
        );
        runOnUiThread(() -> {
            if (hudText != null && hudVisible) {
                hudText.setText(text);
            }
        });
    }
}
