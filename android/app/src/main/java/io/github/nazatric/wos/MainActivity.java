package io.github.nazatric.wos;

import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.net.Uri;
import android.graphics.Rect;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.Bundle;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLControllerManager;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * The SDL activity: the game itself, in its own process (the manifest's android:process) so that
 * the launcher stays alive behind it and can copy the device's log when it dies.
 *
 * <p>The game runs from WOB/game and keeps its files in WOB (both from {@link Places}); the
 * launcher has the storage access granted and the folders made before it starts this activity.
 *
 * <p>SDL's Java side loads the shared libraries by name, "SDL3" by default. The SDK's build names
 * every library with its build type's postfix (libSDL3rd.so for RelWithDebInfo, the same "rd" as
 * the SDK's modules carry), so the name is read from the folder Android put the libraries in.
 *
 * <p>The game is played fullscreen: {@link #enterImmersiveMode()} hides the status bar and the
 * navigation bar (the gesture pill included), keeps the screen on, and draws under the camera
 * cutout. SDL only does this when native code asks it to, and the host does not link SDL, so the
 * activity does it itself, again whenever the window regains focus (a permission prompt, a
 * notification or a dialog takes the system out of immersive mode).
 */
public class MainActivity extends SDLActivity {
    private boolean nativeBridgeReady;
    private InputManager inputManager;
    private int lastLooseDeviceId = -1;
    private final InputManager.InputDeviceListener looseDeviceListener =
            new InputManager.InputDeviceListener() {
                @Override
                public void onInputDeviceAdded(int deviceId) {
                    scanPhysicalGamepads();
                }

                @Override
                public void onInputDeviceChanged(int deviceId) {
                    scanPhysicalGamepads();
                }

                @Override
                public void onInputDeviceRemoved(int deviceId) {
                    if (deviceId == lastLooseDeviceId && nativeBridgeReady && !mBrokenLibraries) {
                        lastLooseDeviceId = -1;
                        try {
                            nativeLooseDisconnect();
                        } catch (UnsatisfiedLinkError ignored) {
                            nativeBridgeReady = false;
                        }
                    }
                    scanPhysicalGamepads();
                }
            };

    private static native void nativeLooseKey(int keyCode, boolean down);
    private static native void nativeLooseAxes(float lx, float ly, float rx, float ry, float lt,
                                               float rt, float hx, float hy);
    private static native void nativeLooseRelease();
    private static native void nativeLooseDisconnect();
    private static native void nativeSetAndroidGamepad(boolean connected, String name,
                                                       int vendorId, int productId);
    private native void nativeRegisterHaptics();
    private native void nativeUpdateCheckResult(int status, String tag, String url, String message);

    private static final String GITHUB_LATEST_RELEASE_URL =
            "https://api.github.com/repos/Nazatric/Web-Of-Shadows-Droid/releases/latest";
    private final ExecutorService updateExecutor = Executors.newSingleThreadExecutor();
    private final AtomicBoolean updateCheckRunning = new AtomicBoolean(false);

    /**
     * Starts a non-blocking check of the latest public GitHub Release. The result is delivered to
     * native code through {@link #nativeUpdateCheckResult}; status codes are 2 = up to date,
     * 3 = update available, 4 = no releases published, 5 = error.
     */
    public boolean checkForUpdates() {
        if (!nativeBridgeReady || mBrokenLibraries) {
            return false;
        }
        if (!updateCheckRunning.compareAndSet(false, true)) {
            return true;
        }
        updateExecutor.execute(() -> {
            int status = 5;
            String tag = "";
            String url = "";
            String message = "Could not check for updates.";
            HttpURLConnection connection = null;
            try {
                connection = (HttpURLConnection) new URL(GITHUB_LATEST_RELEASE_URL).openConnection();
                connection.setRequestMethod("GET");
                connection.setConnectTimeout(8000);
                connection.setReadTimeout(10000);
                connection.setRequestProperty("Accept", "application/vnd.github+json");
                connection.setRequestProperty("User-Agent", "Wos-Android/" + appVersionName());
                int code = connection.getResponseCode();
                if (code == 404) {
                    status = 4;
                    message = "No public releases have been published yet.";
                } else if (code < 200 || code >= 300) {
                    status = 5;
                    message = "GitHub returned HTTP " + code + ".";
                } else {
                    String body = readResponse(connection.getInputStream());
                    JSONObject json = new JSONObject(body);
                    String latest = json.optString("tag_name", "").trim();
                    String releaseUrl = json.optString("html_url", "").trim();
                    if (latest.isEmpty() || releaseUrl.isEmpty()) {
                        status = 5;
                        message = "Latest GitHub Release data is incomplete.";
                    } else if (isNewerVersion(latest, appVersionName())) {
                        status = 3;
                        tag = latest;
                        url = releaseUrl;
                        message = "Update available: " + latest;
                    } else {
                        status = 2;
                        tag = latest;
                        url = releaseUrl;
                        message = "You are on the latest version (" + latest + ").";
                    }
                }
            } catch (Throwable failure) {
                status = 5;
                message = "Could not reach GitHub. Check your connection.";
            } finally {
                if (connection != null) {
                    connection.disconnect();
                }
                updateCheckRunning.set(false);
            }
            try {
                nativeUpdateCheckResult(status, tag, url, message);
            } catch (Throwable ignored) {
                // Native side is not available; the UI keeps its retryable status text.
            }
        });
        return true;
    }

    private String appVersionName() {
        try {
            return getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (Throwable ignored) {
            return "0";
        }
    }

    private static String readResponse(InputStream stream) throws Exception {
        StringBuilder out = new StringBuilder();
        try (BufferedReader reader =
                     new BufferedReader(new InputStreamReader(stream, StandardCharsets.UTF_8))) {
            String line;
            while ((line = reader.readLine()) != null && out.length() < 524288) {
                out.append(line).append('\n');
            }
        }
        return out.toString();
    }

    private static int[] parseVersionParts(String version) {
        int[] parts = new int[8];
        if (version == null) {
            return parts;
        }
        String text = version.trim();
        if (text.startsWith("v") || text.startsWith("V")) {
            text = text.substring(1);
        }
        String[] tokens = text.split("[.\\-_+]");
        int index = 0;
        for (String token : tokens) {
            if (index >= parts.length || token.isEmpty()) {
                continue;
            }
            long value = 0;
            for (int i = 0; i < token.length(); i++) {
                char ch = token.charAt(i);
                if (ch < '0' || ch > '9') {
                    break;
                }
                value = value * 10 + (ch - '0');
                if (value > Integer.MAX_VALUE) {
                    value = Integer.MAX_VALUE;
                    break;
                }
            }
            parts[index++] = (int) value;
        }
        return parts;
    }

    private static boolean isNewerVersion(String latest, String current) {
        int[] lhs = parseVersionParts(latest);
        int[] rhs = parseVersionParts(current);
        for (int i = 0; i < lhs.length; i++) {
            if (lhs[i] != rhs[i]) {
                return lhs[i] > rhs[i];
            }
        }
        return false;
    }

    /** Opens an HTTP/HTTPS URL in the user's browser or matching app (GitHub, Discord). */
    public boolean openExternalUrl(final String url) {
        if (url == null || url.isEmpty()) {
            return false;
        }
        try {
            final Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            startActivity(intent);
            return true;
        } catch (Throwable ignored) {
            return false;
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE);
        inputManager = (InputManager) getSystemService(Context.INPUT_SERVICE);
        if (inputManager != null) {
            inputManager.registerInputDeviceListener(looseDeviceListener, null);
        }
        scanPhysicalGamepads();
        enterImmersiveMode();
        updateGestureExclusion();
        if (Build.VERSION.SDK_INT >= 26) {
            for (View v : new View[] {mSurface, mLayout}) {
                if (v != null) {
                    v.setOnCapturedPointerListener(MainActivity::onCapturedPointer);
                    if (Build.VERSION.SDK_INT >= 29) {
                        v.addOnLayoutChangeListener((view, l, t, r, b, ol, ot, or, ob) ->
                                updateGestureExclusion());
                    }
                }
            }
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        scanPhysicalGamepads();
    }

    @Override
    protected void onPause() {
        releaseLooseGamepad();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        if (inputManager != null) {
            inputManager.unregisterInputDeviceListener(looseDeviceListener);
            inputManager = null;
        }
        updateExecutor.shutdownNow();
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            enterImmersiveMode();
            updateGestureExclusion();
            scanPhysicalGamepads();
        } else {
            releaseLooseGamepad();
        }
    }

    /**
     * The game is played in landscape only. SDL asks the system for the player's current orientation
     * whenever the window is resizable and nobody said which way it goes (its default for an Android
     * window), which silently overrides the manifest's sensorLandscape; this answers that request
     * with landscape instead, whatever way the phone is held.
     */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE);
    }

    @Override
    public void loadLibraries() {
        File logs = Places.logs();
        try {
            super.loadLibraries();
            nativeBridgeReady = true;
            nativeRegisterHaptics();
            scanPhysicalGamepads();
            SetupLog.log(logs, "native libraries loaded from %s (SDL as %s)",
                         getApplicationInfo().nativeLibraryDir, sdlLibraryName());
        } catch (Throwable failure) {
            nativeBridgeReady = false;
            // SDL shows its own dialog; the log is for the player to send.
            SetupLog.log(logs, failure, "loading the native libraries failed: %s", failure.getMessage());
            SetupLog.snapshotLogcat(logs);
            throw failure;
        }
    }

    private static boolean isRejectedAndroidDeviceName(String name) {
        if (name == null) {
            return false;
        }
        String lowered = name.trim().toLowerCase(Locale.ROOT);
        return lowered.equals("touch") || lowered.equals("touch controls")
                || lowered.equals("android controller bridge")
                || lowered.contains("touchscreen") || lowered.contains("touch screen")
                || lowered.contains("accelerometer") || lowered.contains("gyroscope")
                || lowered.contains("magnetometer") || lowered.contains("proximity")
                || lowered.contains("light sensor") || lowered.contains("fingerprint")
                || lowered.contains("uinput-fpc") || lowered.contains("uinput_fpc")
                || lowered.contains("uinput-fp")
                || lowered.contains("uinput-xiaomi") || lowered.contains("uinput_xiaomi")
                || lowered.contains("uinput-goodix") || lowered.contains("uinput-gf")
                || lowered.contains("uinput-silead") || lowered.contains("uinput-chipone")
                || lowered.contains("uinput-fortsense") || lowered.contains("uinput-jiiov")
                || lowered.contains("uinput-egis") || lowered.contains("uinput-elan")
                || lowered.contains("uinput-synaptics") || lowered.contains("uinput-nav")
                || lowered.contains("uinput-sar") || lowered.contains("uinput-hall")
                || lowered.contains("uinput-pen") || lowered.contains("uinput-stylus")
                || lowered.contains("uinput-folio")
                || lowered.contains("uinput-vivo") || lowered.contains("uinput-oppo")
                || lowered.contains("uinput-realme") || lowered.contains("uinput-oneplus")
                || lowered.contains("uinput-huawei") || lowered.contains("uinput-honor")
                || lowered.contains("uinput-qti") || lowered.contains("uinput-msm")
                || lowered.contains("uinput-mtk") || lowered.contains("uinput-thermal")
                || lowered.contains("uinput-battery") || lowered.contains("uinput-pwrkey")
                || lowered.contains("uinput-volkey")
                || lowered.contains("goodix_fp") || lowered.contains("silead_fp")
                || lowered.contains("fpc1020")
                || lowered.contains("xiaomi_touch") || lowered.contains("xiaomi-touch")
                || lowered.contains("virtual keyboard") || lowered.contains("virtual mouse");
    }

    private static boolean isRejectedAndroidDevice(String name, int vendorId, int productId) {
        // Known dummy OEM virtual uinput VID/PID (verified in Xiaomi/Adreno 735 logs:
        // name='uinput-xiaomi' vid=0x0666 pid=0x0888 falsely flagged as SOURCE_GAMEPAD).
        if (vendorId == 0x0666 && productId == 0x0888) {
            return true;
        }
        return isRejectedAndroidDeviceName(name);
    }

    private static boolean isPhysicalGamepadDevice(InputDevice dev) {
        if (dev == null || dev.isVirtual()) {
            return false;
        }
        int sources = dev.getSources();
        boolean isGamepad = (sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD;
        boolean isJoystick = (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
        if (!isGamepad && !isJoystick) {
            return false;
        }
        if (isRejectedAndroidDevice(dev.getName(), dev.getVendorId(), dev.getProductId())) {
            return false;
        }
        if (isGamepad) {
            // Require at least 2 real gamepad keys so 1-key kernel/OEM dummy nodes never hide
            // touch controls (while keeping arcade sticks, Xbox/PS/Switch pads, and handhelds).
            boolean[] keys = dev.hasKeys(KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B,
                    KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_Y,
                    KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_BUTTON_R1,
                    KeyEvent.KEYCODE_BUTTON_START);
            int present = 0;
            if (keys != null) {
                for (boolean k : keys) {
                    if (k) present++;
                }
            }
            if (present < 2) {
                return false;
            }
        } else {
            boolean[] hasFace = dev.hasKeys(KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B);
            if (hasFace == null || hasFace.length < 2 || (!hasFace[0] && !hasFace[1])) {
                return false;
            }
        }
        return true;
    }

    private void scanPhysicalGamepads() {
        if (!nativeBridgeReady || mBrokenLibraries) {
            return;
        }
        InputManager mgr = inputManager;
        if (mgr == null) {
            mgr = (InputManager) getSystemService(Context.INPUT_SERVICE);
        }
        if (mgr == null) {
            return;
        }
        InputDevice found = null;
        int extraCount = 0;
        int[] ids = mgr.getInputDeviceIds();
        if (ids != null) {
            for (int id : ids) {
                InputDevice dev = mgr.getInputDevice(id);
                if (isPhysicalGamepadDevice(dev)) {
                    if (found == null) {
                        found = dev;
                    } else {
                        extraCount++;
                    }
                }
            }
        }
        try {
            if (found != null) {
                String name = found.getName();
                if (name == null || name.isEmpty()) {
                    name = "Android gamepad";
                }
                if (extraCount > 0) {
                    name = name + " (+" + extraCount + " more)";
                }
                nativeSetAndroidGamepad(true, name, found.getVendorId(), found.getProductId());
            } else {
                nativeSetAndroidGamepad(false, "", 0, 0);
            }
        } catch (UnsatisfiedLinkError ignored) {
            nativeBridgeReady = false;
        }
    }

    private boolean isLooseGamepad(InputEvent e, int sources) {
        if (!nativeBridgeReady || mBrokenLibraries || (e.getSource() & sources) == 0
                || SDLControllerManager.isDeviceSDLJoystick(e.getDeviceId())) {
            return false;
        }
        InputDevice dev = e.getDevice();
        if (dev != null && (dev.isVirtual()
                || isRejectedAndroidDevice(dev.getName(), dev.getVendorId(), dev.getProductId()))) {
            return false;
        }
        return true;
    }

    private void releaseLooseGamepad() {
        if (!nativeBridgeReady || mBrokenLibraries) {
            return;
        }
        try {
            nativeLooseRelease();
        } catch (UnsatisfiedLinkError ignored) {
            nativeBridgeReady = false;
        }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        boolean pad = KeyEvent.isGamepadButton(e.getKeyCode())
                || (e.getKeyCode() >= KeyEvent.KEYCODE_DPAD_UP
                    && e.getKeyCode() <= KeyEvent.KEYCODE_DPAD_RIGHT);
        if (pad && isLooseGamepad(e, InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK)) {
            lastLooseDeviceId = e.getDeviceId();
            if (e.getRepeatCount() == 0) {
                try {
                    nativeLooseKey(e.getKeyCode(), e.getAction() == KeyEvent.ACTION_DOWN);
                } catch (UnsatisfiedLinkError ignored) {
                    nativeBridgeReady = false;
                }
            }
            return true;
        }
        return super.dispatchKeyEvent(e);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent e) {
        if (isLooseGamepad(e, InputDevice.SOURCE_JOYSTICK)
                && e.getActionMasked() == MotionEvent.ACTION_MOVE) {
            lastLooseDeviceId = e.getDeviceId();
            try {
                nativeLooseAxes(
                        e.getAxisValue(MotionEvent.AXIS_X),
                        e.getAxisValue(MotionEvent.AXIS_Y),
                        e.getAxisValue(MotionEvent.AXIS_Z),
                        e.getAxisValue(MotionEvent.AXIS_RZ),
                        Math.max(e.getAxisValue(MotionEvent.AXIS_LTRIGGER),
                                 e.getAxisValue(MotionEvent.AXIS_BRAKE)),
                        Math.max(e.getAxisValue(MotionEvent.AXIS_RTRIGGER),
                                 e.getAxisValue(MotionEvent.AXIS_GAS)),
                        e.getAxisValue(MotionEvent.AXIS_HAT_X),
                        e.getAxisValue(MotionEvent.AXIS_HAT_Y));
            } catch (UnsatisfiedLinkError ignored) {
                nativeBridgeReady = false;
            }
            return true;
        }
        return super.dispatchGenericMotionEvent(e);
    }

    private static boolean onCapturedPointer(View view, MotionEvent e) {
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_MOVE:
            case MotionEvent.ACTION_HOVER_MOVE:
                for (int h = 0; h < e.getHistorySize(); h++) {
                    onNativeMouse(0, MotionEvent.ACTION_MOVE, e.getHistoricalX(h),
                                  e.getHistoricalY(h), true);
                }
                onNativeMouse(0, MotionEvent.ACTION_MOVE, e.getX(), e.getY(), true);
                return true;
            case MotionEvent.ACTION_BUTTON_PRESS:
                onNativeMouse(e.getButtonState(), MotionEvent.ACTION_DOWN, 0, 0, true);
                return true;
            case MotionEvent.ACTION_BUTTON_RELEASE:
                onNativeMouse(e.getButtonState(), MotionEvent.ACTION_UP, 0, 0, true);
                return true;
            case MotionEvent.ACTION_SCROLL:
                onNativeMouse(0, MotionEvent.ACTION_SCROLL,
                              e.getAxisValue(MotionEvent.AXIS_HSCROLL),
                              e.getAxisValue(MotionEvent.AXIS_VSCROLL), false);
                return true;
            default:
                return true;
        }
    }

    /** SDL first (by the name it has in this APK), then the host library with SDL_main. */
    @Override
    protected String[] getLibraries() {
        return new String[] {sdlLibraryName(), "main"};
    }

    /** The file name Android extracted SDL as, without "lib" and ".so": SDL3, or SDL3rd. */
    private String sdlLibraryName() {
        String[] files = new File(getApplicationInfo().nativeLibraryDir).list();
        if (files != null) {
            for (String file : files) {
                if (file.startsWith("libSDL3") && file.endsWith(".so")) {
                    return file.substring("lib".length(), file.length() - ".so".length());
                }
            }
        }
        return "SDL3";
    }

    /** Passed to the native main, which writes them at the title layer under the player's config. */
    @Override
    protected String[] getArguments() {
        String root = Places.root().getAbsolutePath();
        String game = Places.game().getAbsolutePath();
        ArrayList<String> args = new ArrayList<>();
        args.add("--wos-host-root");
        args.add(root);
        args.add("--wos-host-game");
        args.add(game);
        args.add("--wos-gpu-inbox");
        args.add(GpuDrivers.inboxDir().getAbsolutePath());
        args.add("--wos-gpu-request");
        args.add(GpuDrivers.requestFile(this).getAbsolutePath());
        String currentLabel = GpuDrivers.selectedId(this) == null ? ""
                : GpuDrivers.selectedName(this);
        args.add("--wos-gpu-current-label");
        args.add(currentLabel);
        File driverDir = GpuDrivers.selectedDir(this);
        String driverLibrary = GpuDrivers.selectedLibrary(this);
        String driverId = GpuDrivers.selectedId(this);
        if (driverDir != null && driverLibrary != null && driverId != null) {
            File tmp = GpuDrivers.tmpDir(this);
            if (!tmp.isDirectory()) {
                tmp.mkdirs();
            }
            args.add("--wos-gpu-driver-dir");
            args.add(driverDir.getAbsolutePath());
            args.add("--wos-gpu-driver-name");
            args.add(driverLibrary);
            args.add("--wos-gpu-driver-id");
            args.add(driverId);
            args.add("--wos-gpu-driver-hook");
            args.add(getApplicationInfo().nativeLibraryDir);
            args.add("--wos-gpu-driver-tmp");
            args.add(tmp.getAbsolutePath());
            args.add("--wos-gpu-driver-ready");
            args.add(GpuDrivers.presentedFile(this).getAbsolutePath());
        }
        return args.toArray(new String[0]);
    }

    /**
     * Sticky immersive mode: neither bar is shown, the game covers the whole panel, and a swipe
     * from an edge only shows the bars for a moment (the system then needs a second swipe to act,
     * so an accidental swipe does not leave the game).
     */
    /**
     * Excludes left/right gameplay edge bands from Android's system Back swipe gesture (API 29+)
     * so rapid web-swinging and camera drags near screen edges never exit gameplay.
     */
    private void updateGestureExclusion() {
        if (Build.VERSION.SDK_INT < 29) {
            return;
        }
        View target = (mSurface != null) ? mSurface : getWindow().getDecorView();
        if (target == null) {
            return;
        }
        int w = target.getWidth();
        int h = target.getHeight();
        if (w <= 0 || h <= 0) {
            return;
        }
        float density = getResources().getDisplayMetrics().density;
        int edgeW = Math.round(36 * density);
        int maxH = Math.min(h, Math.round(200 * density));
        int top = Math.max(0, (h - maxH) / 2);
        Rect left = new Rect(0, top, Math.min(edgeW, w), top + maxH);
        Rect right = new Rect(Math.max(0, w - edgeW), top, w, top + maxH);
        target.setSystemGestureExclusionRects(Arrays.asList(left, right));
    }

    /** Crisp short micro-haptic pulse for suit switch, web strike, and QTE hits. */
    public void triggerHapticPulse(int durationMs) {
        if (durationMs <= 0) {
            return;
        }
        Vibrator v = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
        if (v == null || !v.hasVibrator()) {
            return;
        }
        int clamped = Math.min(durationMs, 60);
        if (Build.VERSION.SDK_INT >= 26) {
            v.vibrate(VibrationEffect.createOneShot(clamped, VibrationEffect.DEFAULT_AMPLITUDE));
        } else {
            v.vibrate(clamped);
        }
    }

    private void enterImmersiveMode() {
        Window window = getWindow();
        if (window == null) {
            return;
        }
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 30 /* Android 11 */) {
            // The content lays out behind the bars and the cutout rather than inside a safe area.
            window.setDecorFitsSystemWindows(false);
            WindowManager.LayoutParams attributes = window.getAttributes();
            attributes.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
            window.setAttributes(attributes);
            WindowInsetsController controller = window.getInsetsController();
            if (controller != null) {
                controller.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                controller.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            // Android 8 to 10 (minSdk 26): the flags immersive mode was made of.
            if (Build.VERSION.SDK_INT >= 28 /* Android 9 */) {
                WindowManager.LayoutParams attributes = window.getAttributes();
                attributes.layoutInDisplayCutoutMode =
                        WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
                window.setAttributes(attributes);
            }
            window.getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }
}
