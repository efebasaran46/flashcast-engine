package com.zerocopystream.receiver;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.os.Build;
import android.os.Bundle;
import android.os.PowerManager;
import android.view.KeyEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.text.InputType;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.net.Inet4Address;
import java.net.NetworkInterface;
import java.util.Enumeration;
import java.util.Locale;

/**
 * Tam ekran SurfaceView uzerinde sifir gecikmeli UDP video izleyici.
 * - Telefon: Ekrana dokununca kose bilgi barini (HUD) goster/gizle.
 * - Android TV: Kumanda OK / DPAD_CENTER / MENU tuslariyla HUD goster/gizle.
 */
public final class MainActivity extends Activity implements SurfaceHolder.Callback, UdpStreamReceiver.StatsListener {

    private SurfaceView surfaceView;
    private LinearLayout waitingPanel;
    private LinearLayout statsCapsule;
    private TextView connectionBadge;
    private TextView localIpText;
    private TextView portText;
    private TextView statsFps;
    private TextView statsLatency;
    private TextView statsBitrate;
    private TextView statsAudio;
    private Button changePortButton;
    private Button refreshButton;
    private UdpStreamReceiver receiver;
    private PowerManager.WakeLock wakeLock;
    private WifiManager.WifiLock wifiLock;
    private int listenPort = StreamProtocol.DEFAULT_PORT;
    private boolean activityStarted;
    private boolean streaming;
    private boolean statsVisible;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(R.layout.activity_main);
        enterImmersiveMode();

        surfaceView = findViewById(R.id.video_surface);
        waitingPanel = findViewById(R.id.waiting_panel);
        statsCapsule = findViewById(R.id.stats_capsule);
        connectionBadge = findViewById(R.id.connection_badge);
        localIpText = findViewById(R.id.local_ip_text);
        portText = findViewById(R.id.port_text);
        statsFps = findViewById(R.id.stats_fps);
        statsLatency = findViewById(R.id.stats_latency);
        statsBitrate = findViewById(R.id.stats_bitrate);
        statsAudio = findViewById(R.id.stats_audio);
        changePortButton = findViewById(R.id.change_port_button);
        refreshButton = findViewById(R.id.refresh_button);

        surfaceView.getHolder().addCallback(this);
        surfaceView.setOnClickListener(view -> toggleStats());
        surfaceView.setOnKeyListener((view, keyCode, event) ->
            event.getAction() == KeyEvent.ACTION_UP && isHudKey(keyCode) && streaming
                && toggleStats());
        changePortButton.setOnClickListener(view -> showPortDialog());
        refreshButton.setOnClickListener(view -> refreshNetworkAddress());
        refreshNetworkAddress();

        String deviceName = Build.MANUFACTURER + " " + Build.MODEL;
        receiver = new UdpStreamReceiver(listenPort, deviceName, this);
        statsCapsule.setVisibility(View.GONE);
    }

    @Override
    protected void onStart() {
        super.onStart();
        activityStarted = true;
        acquireKeepAliveLocks();
        if (receiver != null) {
            receiver.start();
        }
    }

    @Override
    protected void onStop() {
        activityStarted = false;
        if (receiver != null) {
            receiver.stop();
        }
        releaseKeepAliveLocks();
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
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (streaming && isHudKey(keyCode)) {
            toggleStats();
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    private static boolean isHudKey(int keyCode) {
        return keyCode == KeyEvent.KEYCODE_DPAD_CENTER
                || keyCode == KeyEvent.KEYCODE_ENTER
                || keyCode == KeyEvent.KEYCODE_MENU
                || keyCode == KeyEvent.KEYCODE_INFO;
    }

    private boolean toggleStats() {
        statsVisible = !statsVisible;
        statsCapsule.setVisibility(statsVisible ? View.VISIBLE : View.GONE);
        return true;
    }

    private void setStreaming(boolean active) {
        if (streaming == active) {
            return;
        }
        streaming = active;
        connectionBadge.setText(active ? R.string.status_live : R.string.status_waiting);
        connectionBadge.setBackgroundResource(active ? R.drawable.status_live : R.drawable.status_waiting);
        if (active) {
            waitingPanel.animate().alpha(0f).setDuration(220).withEndAction(() -> {
                if (streaming) waitingPanel.setVisibility(View.GONE);
            }).start();
        } else {
            waitingPanel.setVisibility(View.VISIBLE);
            waitingPanel.setAlpha(1f);
            statsVisible = false;
            statsCapsule.setVisibility(View.GONE);
        }
    }

    private void acquireKeepAliveLocks() {
        PowerManager powerManager = (PowerManager) getSystemService(Context.POWER_SERVICE);
        if (powerManager != null) {
            if (wakeLock == null) {
                wakeLock = powerManager.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK,
                        getPackageName() + ":receiver");
                wakeLock.setReferenceCounted(false);
            }
            if (!wakeLock.isHeld()) wakeLock.acquire();
        }

        WifiManager wifiManager = (WifiManager) getApplicationContext()
                .getSystemService(Context.WIFI_SERVICE);
        if (wifiManager != null) {
            if (wifiLock == null) {
                int mode = Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q
                        ? WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                        : WifiManager.WIFI_MODE_FULL_HIGH_PERF;
                wifiLock = wifiManager.createWifiLock(mode, getPackageName() + ":stream");
                wifiLock.setReferenceCounted(false);
            }
            if (!wifiLock.isHeld()) wifiLock.acquire();
        }
    }

    private void releaseKeepAliveLocks() {
        if (wifiLock != null && wifiLock.isHeld()) wifiLock.release();
        if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
    }

    private void refreshNetworkAddress() {
        localIpText.setText("IP: " + getLocalWifiAddress());
        portText.setText(String.format(Locale.US, "Port: %d", listenPort));
    }

    private String getLocalWifiAddress() {
        WifiManager wifiManager = (WifiManager) getApplicationContext()
                .getSystemService(Context.WIFI_SERVICE);
        if (wifiManager != null) {
            @SuppressWarnings("deprecation")
            WifiInfo info = wifiManager.getConnectionInfo();
            if (info != null && info.getIpAddress() != 0) {
                int ip = info.getIpAddress();
                return String.format(Locale.US, "%d.%d.%d.%d", ip & 0xFF,
                        (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, (ip >> 24) & 0xFF);
            }
        }
        try {
            Enumeration<NetworkInterface> interfaces = NetworkInterface.getNetworkInterfaces();
            while (interfaces != null && interfaces.hasMoreElements()) {
                NetworkInterface network = interfaces.nextElement();
                if (!network.isUp() || network.isLoopback()) continue;
                Enumeration<java.net.InetAddress> addresses = network.getInetAddresses();
                while (addresses.hasMoreElements()) {
                    java.net.InetAddress address = addresses.nextElement();
                    if (address instanceof Inet4Address && !address.isLoopbackAddress()) {
                        return address.getHostAddress();
                    }
                }
            }
        } catch (Exception ignored) {
        }
        return "Wi-Fi bağlı değil";
    }

    private void showPortDialog() {
        EditText input = new EditText(this);
        input.setInputType(InputType.TYPE_CLASS_NUMBER);
        input.setSingleLine(true);
        input.setText(String.valueOf(listenPort));
        input.setSelectAllOnFocus(true);
        int padding = (int) (24 * getResources().getDisplayMetrics().density);
        LinearLayout wrapper = new LinearLayout(this);
        wrapper.setPadding(padding, 0, padding, 0);
        wrapper.addView(input, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        new AlertDialog.Builder(this)
                .setTitle(R.string.port_dialog_title)
                .setView(wrapper)
                .setNegativeButton(R.string.cancel, null)
                .setPositiveButton(R.string.apply, (dialog, which) -> {
                    try {
                        int port = Integer.parseInt(input.getText().toString());
                        if (port < 1 || port > 65535) {
                            connectionBadge.setText(R.string.port_invalid);
                            return;
                        }
                        restartReceiver(port);
                    } catch (NumberFormatException ignored) {
                        connectionBadge.setText(R.string.port_invalid);
                    }
                })
                .show();
    }

    private void restartReceiver(int port) {
        if (receiver != null) receiver.stop();
        listenPort = port;
        refreshNetworkAddress();
        String deviceName = Build.MANUFACTURER + " " + Build.MODEL;
        receiver = new UdpStreamReceiver(listenPort, deviceName, this);
        setStreaming(false);
        if (activityStarted) receiver.start();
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
        runOnUiThread(() -> {
            statsFps.setText(String.format(Locale.US, "FPS %.1f", stats.fps));
            statsLatency.setText(String.format(Locale.US, "Gecikme %.2f ms", stats.decodeLatencyMs));
            statsBitrate.setText(String.format(Locale.US, "Bitrate %.1f Mbps", stats.bandwidthMbps));
            statsAudio.setText(getString(R.string.stats_audio) + " " +
                    getString(stats.audioActive ? R.string.audio_active : R.string.audio_waiting));
        });
    }

    @Override
    public void onStreamState(boolean active) {
        runOnUiThread(() -> setStreaming(active));
    }

    @Override
    public void onReceiverError(String message) {
        runOnUiThread(() -> {
            if (!streaming) connectionBadge.setText(message);
        });
    }
}
