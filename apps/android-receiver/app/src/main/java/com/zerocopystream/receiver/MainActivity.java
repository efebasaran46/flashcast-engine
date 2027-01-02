package com.zerocopystream.receiver;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.media.projection.MediaProjectionManager;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.os.PowerManager;
import android.text.InputType;
import android.util.DisplayMetrics;
import android.view.KeyEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.TextView;

import java.net.Inet4Address;
import java.net.NetworkInterface;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.Locale;

/**
 * FlashCast ana ekrani.
 * - Yayin Izle (Receiver): tam ekran SurfaceView uzerinde sifir gecikmeli UDP video izler.
 * - Ekrani Yansit (Sender): MediaProjection + MediaCodec ile ekrani/sesi hedefe gonderir.
 */
public final class MainActivity extends Activity
        implements SurfaceHolder.Callback, UdpStreamReceiver.StatsListener, ScreenCastService.Listener {

    private static final int REQUEST_AUDIO_PERMISSION = 2001;
    private static final int REQUEST_MEDIA_PROJECTION = 2002;

    private SurfaceView surfaceView;
    private View waitingPanel;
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

    private LinearLayout modeBar;
    private Button modeReceiverButton;
    private Button modeSenderButton;
    private View senderPanel;
    private EditText senderIpInput;
    private RadioGroup senderQualityGroup;
    private RadioGroup senderFpsGroup;
    private RadioGroup senderBitrateGroup;
    private RadioGroup senderCodecGroup;
    private CheckBox senderAudioCheck;
    private Button senderToggleButton;
    private TextView senderLiveStats;
    private TextView senderStatusText;
    private boolean senderMode;
    private boolean senderStreaming;
    private boolean pendingStartAfterAudioPermission;
    private boolean updatingFpsOptions;
    private final HashMap<String, Boolean> fpsSupportCache = new HashMap<>();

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

        modeBar = findViewById(R.id.mode_bar);
        modeReceiverButton = findViewById(R.id.mode_receiver_button);
        modeSenderButton = findViewById(R.id.mode_sender_button);
        senderPanel = findViewById(R.id.sender_panel);
        senderIpInput = findViewById(R.id.sender_ip_input);
        senderQualityGroup = findViewById(R.id.sender_quality_group);
        senderFpsGroup = findViewById(R.id.sender_fps_group);
        senderBitrateGroup = findViewById(R.id.sender_bitrate_group);
        senderCodecGroup = findViewById(R.id.sender_codec_group);
        senderAudioCheck = findViewById(R.id.sender_audio_check);
        senderToggleButton = findViewById(R.id.sender_toggle_button);
        senderLiveStats = findViewById(R.id.sender_live_stats);
        senderStatusText = findViewById(R.id.sender_status_text);

        surfaceView.getHolder().addCallback(this);
        surfaceView.setOnClickListener(view -> toggleStats());
        surfaceView.setOnKeyListener((view, keyCode, event) ->
            event.getAction() == KeyEvent.ACTION_UP && isHudKey(keyCode) && streaming
                && toggleStats());
        changePortButton.setOnClickListener(view -> showPortDialog());
        refreshButton.setOnClickListener(view -> refreshNetworkAddress());

        modeReceiverButton.setOnClickListener(view -> setMode(false));
        modeSenderButton.setOnClickListener(view -> setMode(true));
        senderToggleButton.setOnClickListener(view -> onSenderToggleClicked());
        senderQualityGroup.setOnCheckedChangeListener((group, checkedId) ->
                updateFpsCapabilities());
        senderCodecGroup.setOnCheckedChangeListener((group, checkedId) ->
                updateFpsCapabilities());
        updateModeButtons();
        updateSenderControls();
        updateFpsCapabilities();
        refreshNetworkAddress();

        String deviceName = Build.MANUFACTURER + " " + Build.MODEL;
        receiver = new UdpStreamReceiver(listenPort, deviceName, this);
        statsCapsule.setVisibility(View.GONE);
        senderPanel.setVisibility(View.GONE);
    }

    @Override
    protected void onStart() {
        super.onStart();
        activityStarted = true;
        ScreenCastService.setListener(this);
        if (senderMode) {
            senderStreaming = ScreenCastService.isStreaming();
            updateSenderControls();
            if (senderStreaming) {
                senderStatusText.setText("Ekran yansitma aktif.");
            }
        } else {
            acquireKeepAliveLocks();
            if (receiver != null) {
                receiver.start();
            }
        }
    }

    @Override
    protected void onStop() {
        activityStarted = false;
        ScreenCastService.setListener(null);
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
        if (streaming && !senderMode && isHudKey(keyCode)) {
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
        if (senderMode) {
            if (!active) {
                statsVisible = false;
                statsCapsule.setVisibility(View.GONE);
            }
            return;
        }
        modeBar.setVisibility(active ? View.GONE : View.VISIBLE);
        if (active) {
            waitingPanel.animate().alpha(0f).setDuration(220).withEndAction(() -> {
                if (streaming && !senderMode) waitingPanel.setVisibility(View.GONE);
            }).start();
        } else {
            waitingPanel.setVisibility(View.VISIBLE);
            waitingPanel.setAlpha(1f);
            statsVisible = false;
            statsCapsule.setVisibility(View.GONE);
        }
    }

    private void setMode(boolean sender) {
        if (senderMode == sender) {
            updateModeButtons();
            return;
        }
        senderMode = sender;
        if (sender) {
            if (receiver != null) {
                receiver.stop();
            }
            releaseKeepAliveLocks();
            setStreaming(false);
            waitingPanel.setVisibility(View.GONE);
            surfaceView.setVisibility(View.GONE);
            statsCapsule.setVisibility(View.GONE);
            senderPanel.setVisibility(View.VISIBLE);
            modeBar.setVisibility(View.VISIBLE);
            senderStreaming = ScreenCastService.isStreaming();
            if (senderStreaming) {
                senderStatusText.setText("Ekran yansitma aktif.");
            } else {
                senderStatusText.setText(R.string.sender_status_idle);
            }
            updateSenderControls();
        } else {
            if (senderStreaming || ScreenCastService.isStreaming()) {
                stopService(new Intent(this, ScreenCastService.class));
            }
            senderStreaming = false;
            senderPanel.setVisibility(View.GONE);
            surfaceView.setVisibility(View.VISIBLE);
            waitingPanel.setVisibility(View.VISIBLE);
            waitingPanel.setAlpha(1f);
            statsCapsule.setVisibility(View.GONE);
            modeBar.setVisibility(View.VISIBLE);
            updateSenderControls();
            updateModeButtons();
            if (activityStarted) {
                acquireKeepAliveLocks();
                if (receiver != null) {
                    receiver.start();
                }
            }
        }
        updateModeButtons();
    }

    private void updateModeButtons() {
        if (modeReceiverButton == null || modeSenderButton == null) {
            return;
        }
        int lightText = 0xFFF0F6FC;
        int darkText = 0xFF0D1117;
        modeReceiverButton.setBackgroundResource(
                senderMode ? R.drawable.action_button : R.drawable.primary_button);
        modeReceiverButton.setTextColor(senderMode ? lightText : darkText);
        modeSenderButton.setBackgroundResource(
                senderMode ? R.drawable.primary_button : R.drawable.action_button);
        modeSenderButton.setTextColor(senderMode ? darkText : lightText);
    }

    private void updateSenderControls() {
        if (senderToggleButton == null) {
            return;
        }
        boolean idle = !senderStreaming;
        senderIpInput.setEnabled(idle);
        setRadioGroupEnabled(senderQualityGroup, idle);
        setRadioGroupEnabled(senderBitrateGroup, idle);
        setRadioGroupEnabled(senderCodecGroup, idle);
        senderAudioCheck.setEnabled(idle);
        updateFpsCapabilities();
        senderToggleButton.setText(senderStreaming ? R.string.sender_stop : R.string.sender_start);
        if (senderLiveStats != null) {
            senderLiveStats.setVisibility(senderStreaming ? View.VISIBLE : View.GONE);
        }
    }

    private static void setRadioGroupEnabled(RadioGroup group, boolean enabled) {
        if (group == null) {
            return;
        }
        for (int i = 0; i < group.getChildCount(); i++) {
            group.getChildAt(i).setEnabled(enabled);
        }
    }

    private int selectedResolutionShortSide() {
        int id = senderQualityGroup != null
                ? senderQualityGroup.getCheckedRadioButtonId()
                : R.id.sender_res_720;
        if (id == R.id.sender_res_1080) {
            return 1080;
        }
        if (id == R.id.sender_res_540) {
            return 540;
        }
        return 720;
    }

    private int selectedFps() {
        int id = senderFpsGroup != null
                ? senderFpsGroup.getCheckedRadioButtonId()
                : R.id.sender_fps_60;
        if (id == R.id.sender_fps_30) {
            return 30;
        }
        if (id == R.id.sender_fps_90) {
            return 90;
        }
        if (id == R.id.sender_fps_120) {
            return 120;
        }
        return 60;
    }

    private int selectedBitrateBps() {
        int id = senderBitrateGroup != null
                ? senderBitrateGroup.getCheckedRadioButtonId()
                : R.id.sender_bitrate_6;
        if (id == R.id.sender_bitrate_4) {
            return 4_000_000;
        }
        if (id == R.id.sender_bitrate_10) {
            return 10_000_000;
        }
        if (id == R.id.sender_bitrate_15) {
            return 15_000_000;
        }
        return 6_000_000;
    }

    private String selectedCodecMime() {
        int id = senderCodecGroup != null
                ? senderCodecGroup.getCheckedRadioButtonId()
                : R.id.sender_codec_h264;
        return id == R.id.sender_codec_h265
                ? StreamProtocol.MIME_HEVC : StreamProtocol.MIME_H264;
    }

    /**
     * Telefonun fiziksel ekran en-boy oranini koruyarak kisa kenari hedef
     * cozunurluge esitler (ornek: 20:9 ekran + 720p -> 1600x720).
     */
    @SuppressWarnings("deprecation")
    private int[] computeTargetSize(int shortSide) {
        DisplayMetrics metrics = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(metrics);
        int realW = metrics.widthPixels;
        int realH = metrics.heightPixels;
        if (realW <= 0 || realH <= 0) {
            DisplayMetrics fallback = getResources().getDisplayMetrics();
            realW = fallback.widthPixels;
            realH = fallback.heightPixels;
        }
        boolean landscape = realW >= realH;
        int longSide = Math.max(realW, realH);
        int shortReal = Math.max(1, Math.min(realW, realH));
        double aspect = (double) longSide / (double) shortReal;
        int scaledShort = shortSide & ~1;
        if (scaledShort < 2) {
            scaledShort = 2;
        }
        int scaledLong = (int) Math.round(scaledShort * aspect);
        scaledLong = (scaledLong + 1) & ~1;
        if (scaledLong < scaledShort) {
            scaledLong = scaledShort;
        }
        return landscape
                ? new int[]{scaledLong, scaledShort}
                : new int[]{scaledShort, scaledLong};
    }

    private boolean isFpsSupportedCached(String mime, int width, int height, int fps) {
        String key = mime + "|" + width + "x" + height + "@" + fps;
        Boolean cached = fpsSupportCache.get(key);
        if (cached != null) {
            return cached;
        }
        boolean supported = ScreenStreamer.isFpsSupported(mime, width, height, fps);
        fpsSupportCache.put(key, supported);
        return supported;
    }

    private void updateFpsCapabilities() {
        if (updatingFpsOptions || senderQualityGroup == null || senderFpsGroup == null
                || senderCodecGroup == null) {
            return;
        }
        updatingFpsOptions = true;
        try {
            boolean idle = !senderStreaming;
            int[] size = computeTargetSize(selectedResolutionShortSide());
            String mime = selectedCodecMime();
            int[] ids = {R.id.sender_fps_30, R.id.sender_fps_60,
                    R.id.sender_fps_90, R.id.sender_fps_120};
            int[] values = {30, 60, 90, 120};
            for (int i = 0; i < ids.length; i++) {
                RadioButton button = findViewById(ids[i]);
                boolean hwSupported = values[i] <= 60
                        || isFpsSupportedCached(mime, size[0], size[1], values[i]);
                button.setEnabled(idle && hwSupported);
                button.setAlpha(hwSupported ? 1f : 0.4f);
            }
            RadioButton fps90 = findViewById(R.id.sender_fps_90);
            RadioButton fps120 = findViewById(R.id.sender_fps_120);
            int checked = senderFpsGroup.getCheckedRadioButtonId();
            if (idle && ((checked == R.id.sender_fps_90 && !fps90.isEnabled())
                    || (checked == R.id.sender_fps_120 && !fps120.isEnabled()))) {
                senderFpsGroup.check(R.id.sender_fps_60);
            }
        } finally {
            updatingFpsOptions = false;
        }
    }

    private void onSenderToggleClicked() {
        if (senderStreaming) {
            senderStreaming = false;
            updateSenderControls();
            senderStatusText.setText(R.string.sender_stopping);
            stopService(new Intent(this, ScreenCastService.class));
            return;
        }
        String ip = senderIpInput.getText().toString().trim();
        if (!isValidIpv4(ip)) {
            senderStatusText.setText(R.string.sender_ip_invalid);
            senderIpInput.requestFocus();
            return;
        }
        if (senderAudioCheck.isChecked() && Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            senderAudioCheck.setChecked(false);
            senderStatusText.setText(R.string.sender_audio_unsupported);
        }
        if (senderAudioCheck.isChecked()
                && checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                        != PackageManager.PERMISSION_GRANTED) {
            pendingStartAfterAudioPermission = true;
            requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO},
                    REQUEST_AUDIO_PERMISSION);
            return;
        }
        requestMediaProjection();
    }

    private void requestMediaProjection() {
        MediaProjectionManager manager =
                (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);
        if (manager == null) {
            senderStatusText.setText(R.string.sender_permission_denied);
            return;
        }
        startActivityForResult(manager.createScreenCaptureIntent(), REQUEST_MEDIA_PROJECTION);
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions,
                                           int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQUEST_AUDIO_PERMISSION || !pendingStartAfterAudioPermission) {
            return;
        }
        pendingStartAfterAudioPermission = false;
        boolean granted = grantResults.length > 0
                && grantResults[0] == PackageManager.PERMISSION_GRANTED;
        if (!granted) {
            senderAudioCheck.setChecked(false);
            senderStatusText.setText(R.string.sender_audio_denied);
        }
        requestMediaProjection();
    }

    @Override
    public void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQUEST_MEDIA_PROJECTION) {
            return;
        }
        if (resultCode != RESULT_OK || data == null) {
            senderStatusText.setText(R.string.sender_permission_denied);
            return;
        }
        String ip = senderIpInput.getText().toString().trim();
        if (!isValidIpv4(ip)) {
            senderStatusText.setText(R.string.sender_ip_invalid);
            return;
        }
        int[] size = computeTargetSize(selectedResolutionShortSide());
        int width = size[0];
        int height = size[1];
        int bitrate = selectedBitrateBps();
        int fps = selectedFps();
        String codecMime = selectedCodecMime();
        boolean audio = senderAudioCheck.isChecked();

        Intent serviceIntent = new Intent(this, ScreenCastService.class);
        serviceIntent.setAction(ScreenCastService.ACTION_START);
        serviceIntent.putExtra(ScreenCastService.EXTRA_RESULT_CODE, resultCode);
        serviceIntent.putExtra(ScreenCastService.EXTRA_RESULT_DATA, data);
        serviceIntent.putExtra(ScreenCastService.EXTRA_IP, ip);
        serviceIntent.putExtra(ScreenCastService.EXTRA_PORT, StreamProtocol.DEFAULT_PORT);
        serviceIntent.putExtra(ScreenCastService.EXTRA_WIDTH, width);
        serviceIntent.putExtra(ScreenCastService.EXTRA_HEIGHT, height);
        serviceIntent.putExtra(ScreenCastService.EXTRA_BITRATE, bitrate);
        serviceIntent.putExtra(ScreenCastService.EXTRA_FPS, fps);
        serviceIntent.putExtra(ScreenCastService.EXTRA_CODEC, codecMime);
        serviceIntent.putExtra(ScreenCastService.EXTRA_AUDIO, audio);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            startForegroundService(serviceIntent);
        } else {
            startService(serviceIntent);
        }
        senderStreaming = true;
        if (senderLiveStats != null) {
            senderLiveStats.setText(R.string.sender_live_stats_placeholder);
        }
        updateSenderControls();
        senderStatusText.setText(R.string.sender_starting);
    }

    private static boolean isValidIpv4(String text) {
        if (text == null) {
            return false;
        }
        String[] parts = text.split("\\.", -1);
        if (parts.length != 4) {
            return false;
        }
        for (String part : parts) {
            if (part.isEmpty() || part.length() > 3) {
                return false;
            }
            try {
                int value = Integer.parseInt(part);
                if (value < 0 || value > 255) {
                    return false;
                }
            } catch (NumberFormatException e) {
                return false;
            }
        }
        return true;
    }

    @Override
    public void onScreenCastState(boolean running, String message) {
        boolean wasStreaming = senderStreaming;
        senderStreaming = running;
        if (message != null && !message.isEmpty()) {
            senderStatusText.setText(message);
        }
        if (running && !wasStreaming && senderLiveStats != null) {
            senderLiveStats.setText(R.string.sender_live_stats_placeholder);
        }
        updateSenderControls();
    }

    @Override
    public void onScreenCastStats(double fps, double mbps) {
        if (senderMode && senderStreaming && senderLiveStats != null) {
            senderLiveStats.setText(String.format(Locale.US,
                    "FPS %.1f · %.2f Mbps", fps, mbps));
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
        if (activityStarted && !senderMode) receiver.start();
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
