package io.github.nazatric.wos;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * What the app opens on: give storage access once, choose your own ISO once, then play.
 *
 * <p>Everything lives in one folder of shared storage the player can see with a file manager,
 * Internal storage/WOB ({@link Places}): the game in game/, an extraction in progress in
 * game-partial/, and every log in LOGS/. Android 11 and later ask for "all files access" for that;
 * the first screen explains it and opens the settings page.
 *
 * <p>The ISO button opens Android's file picker; the chosen Xbox 360 disc image is read where it
 * lies (Downloads, an SD card, a USB drive - nothing is uploaded and the file is not modified) and
 * its files are extracted into game-partial/, which is renamed to game/ when complete. Then the
 * button is Play, and every launch after that starts the game at once.
 *
 * <p>The game's code is compiled into the APK, so the executable on the disc is checked against
 * the one this build was made from when the build recorded it (an asset the CI writes when it has
 * the game): a disc of another version would not match the code that runs it.
 *
 * <p>The game runs in its own process; this activity stays alive behind it, so when the game
 * crashes or closes, onResume copies the device's log (the crash's signal and backtrace included)
 * into LOGS/logcat.txt, next to the game's own log and launcher.log.
 */
public class LauncherActivity extends Activity {
    private static final int REQUEST_ISO = 1;
    private static final int REQUEST_STORAGE = 2;
    private static final int REQUEST_GPU_DRIVER = 3;
    /** The CI writes the executable's SHA-256 here when it builds with the game. */
    private static final String EXPECTED_HASH_ASSET = "wos-expected-xex.sha256";
    private static final String PREFS = "launcher";
    private static final String KEY_GAME_RUNNING = "game_running";
    private static final String KEY_GAME_STARTED_AT = "game_started_at";
    private static final String KEY_AUTO_LAUNCH_PENDING = "auto_launch_pending";
    private static final String CONFIG_FILE_NAME = "Spiderman Web Of Shadows.toml";
    private static final String LEGACY_CONFIG_FILE_NAME = "wos.toml";

    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private TextView statusView;
    private ProgressBar progressBar;
    private Button primaryButton;
    private Button secondaryButton;
    private TextView gpuDriverView;
    private Button importGpuButton;
    private Button systemGpuButton;
    private Button removeGpuButton;
    private boolean busy;
    private boolean autoLaunchedThisCreate;
    /** LOGS/, once storage access is granted and the folders exist; null before that. */
    private File logs;
    private SharedPreferences prefs;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        if (state == null && tryAutoLaunch()) {
            return;
        }
        ensureInterface();
        refresh();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (autoLaunchedThisCreate) {
            autoLaunchedThisCreate = false;
            return;
        }
        if (prefs.getBoolean(KEY_GAME_RUNNING, false)) {
            boolean wasAutoLaunched = prefs.getBoolean(KEY_AUTO_LAUNCH_PENDING, false);
            onGameReturned(wasAutoLaunched);
            if (wasAutoLaunched && isSkipLauncherEnabled()) {
                return;
            }
        }
        ensureInterface();
        checkGpuDriverSentinel();
        applyGpuDriverRequest();
        refresh();
    }

    @Override
    protected void onDestroy() {
        worker.shutdown();
        super.onDestroy();
    }

    // --- the interface ---

    private void buildInterface() {
        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);

        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setGravity(Gravity.CENTER);
        int padding = (int) (16 * getResources().getDisplayMetrics().density);
        layout.setPadding(padding, padding, padding, padding);
        layout.setLayoutParams(new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView title = new TextView(this);
        title.setText(R.string.launcher_title);
        title.setTextSize(24);
        title.setGravity(Gravity.CENTER);
        layout.addView(title);

        statusView = new TextView(this);
        statusView.setTextSize(15);
        statusView.setGravity(Gravity.CENTER);
        statusView.setPadding(0, padding, 0, padding / 2);
        layout.addView(statusView);

        progressBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progressBar.setIndeterminate(false);
        progressBar.setMax(1000);
        LinearLayout.LayoutParams progressParams =
                new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                                              LinearLayout.LayoutParams.WRAP_CONTENT);
        layout.addView(progressBar, progressParams);

        primaryButton = new Button(this);
        primaryButton.setOnClickListener(view -> onPrimary());
        layout.addView(primaryButton, buttonParams());

        secondaryButton = new Button(this);
        secondaryButton.setOnClickListener(view -> pickIso());
        layout.addView(secondaryButton, buttonParams());

        gpuDriverView = new TextView(this);
        gpuDriverView.setGravity(Gravity.CENTER);
        gpuDriverView.setPadding(0, padding / 2, 0, padding / 4);
        layout.addView(gpuDriverView);

        boolean stackGpuButtons = getResources().getConfiguration().screenWidthDp < 520;
        LinearLayout gpuRow = new LinearLayout(this);
        gpuRow.setOrientation(stackGpuButtons ? LinearLayout.VERTICAL : LinearLayout.HORIZONTAL);
        gpuRow.setBaselineAligned(false);
        importGpuButton = new Button(this);
        importGpuButton.setText(R.string.launcher_gpu_import);
        importGpuButton.setOnClickListener(view -> pickGpuDriver());
        gpuRow.addView(importGpuButton, stackGpuButtons ? buttonParams() : weightParams());
        systemGpuButton = new Button(this);
        systemGpuButton.setText(R.string.launcher_gpu_system);
        systemGpuButton.setOnClickListener(view -> useSystemGpuDriver());
        gpuRow.addView(systemGpuButton, stackGpuButtons ? buttonParams() : weightParams());
        removeGpuButton = new Button(this);
        removeGpuButton.setText(R.string.launcher_gpu_remove);
        removeGpuButton.setOnClickListener(view -> removeGpuDriver());
        gpuRow.addView(removeGpuButton, stackGpuButtons ? buttonParams() : weightParams());
        layout.addView(gpuRow, buttonParams());

        scroll.addView(layout);
        setContentView(scroll);
    }

    private LinearLayout.LayoutParams buttonParams() {
        return new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                                             LinearLayout.LayoutParams.WRAP_CONTENT);
    }

    private LinearLayout.LayoutParams weightParams() {
        return new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
    }

    /** Updates the GPU driver row: selected driver label and available actions. */
    private void refreshGpuDriverRow() {
        if (gpuDriverView == null) {
            return;
        }
        String id = GpuDrivers.selectedId(this);
        if (id == null) {
            gpuDriverView.setText(R.string.launcher_gpu_current_system);
        } else {
            gpuDriverView.setText(getString(R.string.launcher_gpu_current_custom,
                                             GpuDrivers.selectedName(this),
                                             String.valueOf(GpuDrivers.selectedLibrary(this))));
        }
        boolean custom = id != null;
        importGpuButton.setEnabled(!busy);
        systemGpuButton.setEnabled(!busy && custom);
        removeGpuButton.setEnabled(!busy && custom);
    }

    private void setButton(Button button, int label, boolean enabled) {
        button.setText(label);
        button.setEnabled(enabled);
    }

    private void ensureInterface() {
        if (statusView == null) {
            buildInterface();
        }
    }

    /**
     * When the player enabled "SKIP PLAY SCREEN" in Options -> Game, launch MainActivity directly
     * without building or flashing the launcher UI. Turns itself off automatically if game files,
     * title code, or storage access are missing, or if the previous run ended uncleanly.
     */
    private boolean tryAutoLaunch() {
        if (!Places.hasAccess(this)) {
            return false;
        }
        if (!openFolders()) {
            return false;
        }
        if (!isSkipLauncherEnabled()) {
            return false;
        }
        if (prefs.getBoolean(KEY_GAME_RUNNING, false)) {
            disableSkipLauncher("previous launch did not exit cleanly");
            return false;
        }
        if (!hasTitleCode()) {
            disableSkipLauncher("this build has no game executable");
            return false;
        }
        if (!Places.hasExecutable(Places.game())) {
            disableSkipLauncher("game files not found");
            return false;
        }
        checkGpuDriverSentinel();
        applyGpuDriverRequest();
        SetupLog.log(logs, "skip_launcher enabled: launching game directly");
        autoLaunchedThisCreate = true;
        prefs.edit().putBoolean(KEY_AUTO_LAUNCH_PENDING, true).apply();
        startGame();
        return true;
    }

    private File activeConfigFile() {
        File primary = new File(Places.root(), CONFIG_FILE_NAME);
        if (primary.isFile()) {
            return primary;
        }
        File legacy = new File(Places.root(), LEGACY_CONFIG_FILE_NAME);
        return legacy.isFile() ? legacy : null;
    }

    private boolean isSkipLauncherEnabled() {
        File cfg = activeConfigFile();
        if (cfg == null) {
            return false;
        }
        try {
            boolean inWos = false;
            for (String raw : Files.readAllLines(cfg.toPath(), StandardCharsets.UTF_8)) {
                String line = raw.trim();
                if (line.startsWith("[") && line.endsWith("]")) {
                    inWos = "[wos]".equals(line);
                    continue;
                }
                if (inWos && line.startsWith("skip_launcher")) {
                    int eq = line.indexOf('=');
                    if (eq > 0) {
                        String val = line.substring(eq + 1).trim();
                        int hash = val.indexOf('#');
                        if (hash >= 0) {
                            val = val.substring(0, hash).trim();
                        }
                        return "true".equalsIgnoreCase(val);
                    }
                }
            }
        } catch (IOException | RuntimeException ignored) {
            return false;
        }
        return false;
    }

    private void disableSkipLauncher(String reason) {
        File cfg = activeConfigFile();
        if (cfg != null) {
            try {
                java.util.List<String> lines = Files.readAllLines(cfg.toPath(), StandardCharsets.UTF_8);
                boolean inWos = false;
                boolean changed = false;
                for (int i = 0; i < lines.size(); i++) {
                    String trimmed = lines.get(i).trim();
                    if (trimmed.startsWith("[") && trimmed.endsWith("]")) {
                        inWos = "[wos]".equals(trimmed);
                        continue;
                    }
                    if (inWos && trimmed.startsWith("skip_launcher")) {
                        int eq = trimmed.indexOf('=');
                        if (eq > 0) {
                            lines.set(i, "skip_launcher = false");
                            changed = true;
                            break;
                        }
                    }
                }
                if (changed) {
                    Files.write(cfg.toPath(), lines, StandardCharsets.UTF_8);
                }
            } catch (IOException | RuntimeException failure) {
                SetupLog.log(logs, failure, "could not disable skip_launcher: %s", failure.getMessage());
            }
        }
        SetupLog.log(logs, "skip_launcher auto-disabled: %s", reason);
        Toast.makeText(this, getString(R.string.launcher_skip_disabled, reason), Toast.LENGTH_LONG).show();
    }

    /** Shows what the player can do now: give storage access, choose an ISO, or play. */
    private void refresh() {
        ensureInterface();
        refreshGpuDriverRow();
        if (busy) {
            return;
        }
        if (!Places.hasAccess(this)) {
            showStorageNeeded();
            return;
        }
        if (logs == null && !openFolders()) {
            return;
        }
        File game = Places.game();
        boolean installed = Places.hasExecutable(game);
        boolean titleCode = hasTitleCode();
        progressBar.setVisibility(View.GONE);  // shown while an image is being extracted
        if (installed) {
            String ready = getString(R.string.launcher_ready, game.getAbsolutePath(),
                                     logs.getAbsolutePath());
            if (!titleCode) {
                ready += "\n\n" + getString(R.string.launcher_no_title_code);
            }
            statusView.setText(ready);
            setButton(primaryButton, R.string.launcher_play, titleCode);
            secondaryButton.setVisibility(View.VISIBLE);
            setButton(secondaryButton, R.string.launcher_choose_again, true);
        } else {
            String ask = getString(R.string.launcher_choose, game.getAbsolutePath());
            if (!titleCode) {
                ask += "\n\n" + getString(R.string.launcher_no_title_code);
            }
            statusView.setText(ask);
            setButton(primaryButton, R.string.launcher_choose_iso, true);
            secondaryButton.setVisibility(View.GONE);
        }
    }

    private void showStorageNeeded() {
        progressBar.setVisibility(View.GONE);
        statusView.setText(getString(R.string.launcher_storage_needed, Places.root().getAbsolutePath()));
        setButton(primaryButton, R.string.launcher_storage_button, true);
        secondaryButton.setVisibility(View.GONE);
    }

    /** Creates WOB and LOGS, then starts this session's launcher.log. False when that failed. */
    private boolean openFolders() {
        try {
            Places.ensureFolders();
        } catch (IOException | RuntimeException failure) {
            statusView.setText(getString(R.string.launcher_folder_failed, Places.root().getAbsolutePath(),
                                          failure.getMessage()));
            setButton(primaryButton, R.string.launcher_storage_button, true);
            secondaryButton.setVisibility(View.GONE);
            return false;
        }
        File gpuInbox = GpuDrivers.inboxDir();
        if (!gpuInbox.isDirectory() && !gpuInbox.mkdirs()) {
            SetupLog.log(Places.logs(), "could not create GPU driver inbox %s", gpuInbox.getAbsolutePath());
        }
        logs = Places.logs();
        SetupLog.rotate(logs);
        SetupLog.log(logs, "launcher started: app %s, Android %s (API %d), %s %s", appVersion(),
                     Build.VERSION.RELEASE, Build.VERSION.SDK_INT, Build.MANUFACTURER, Build.MODEL);
        SetupLog.log(logs, "folders: %s (game %s, logs %s, mods %s); game code in this build: %s",
                     Places.root().getAbsolutePath(), Places.game().getAbsolutePath(),
                     logs.getAbsolutePath(), Places.mods().getAbsolutePath(), hasTitleCode());
        return true;
    }

    private void onPrimary() {
        if (!Places.hasAccess(this)) {
            requestStorageAccess();
        } else if (Places.hasExecutable(Places.game()) && hasTitleCode()) {
            startGame();
        } else {
            pickIso();
        }
    }

    // --- storage access ---

    private void requestStorageAccess() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            requestPermissions(Places.LEGACY_PERMISSIONS, REQUEST_STORAGE);
            return;
        }
        try {
            startActivity(Places.accessSettingsIntent(this));
        } catch (ActivityNotFoundException noAppPage) {
            try {
                startActivity(Places.accessSettingsFallbackIntent());
            } catch (ActivityNotFoundException noPage) {
                showFailure(getString(R.string.launcher_no_settings_page), noPage);
            }
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        if (requestCode == REQUEST_STORAGE) {
            refresh();
        }
    }

    /** Whether this APK carries the game's compiled code (a build made with the game's executable). */
    private boolean hasTitleCode() {
        return new File(getApplicationInfo().nativeLibraryDir, "libmain.so").isFile();
    }

    private String appVersion() {
        try {
            return getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (android.content.pm.PackageManager.NameNotFoundException absent) {
            return "?";
        }
    }

    // --- GPU driver (rootless custom Vulkan driver) ---

    private void pickGpuDriver() {
        if (busy) {
            return;
        }
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try {
            startActivityForResult(intent, REQUEST_GPU_DRIVER);
        } catch (ActivityNotFoundException exception) {
            showFailure(getString(R.string.launcher_no_picker), exception);
        }
    }

    private void useSystemGpuDriver() {
        if (busy || GpuDrivers.selectedId(this) == null) {
            return;
        }
        GpuDrivers.selectSystemDefault(this);
        SetupLog.log(logs, "GPU driver: switched to System Default");
        refresh();
    }

    private void removeGpuDriver() {
        if (busy || GpuDrivers.selectedId(this) == null) {
            return;
        }
        String removed = GpuDrivers.selectedName(this);
        GpuDrivers.removeSelected(this);
        SetupLog.log(logs, "GPU driver removed: %s (now System Default)", removed);
        refresh();
    }

    private void importGpuDriver(Uri uri) {
        if (busy) {
            return;
        }
        busy = true;
        primaryButton.setEnabled(false);
        secondaryButton.setEnabled(false);
        refreshGpuDriverRow();
        SetupLog.log(logs, "GPU driver archive picked: %s", uri);
        worker.execute(() -> {
            try {
                GpuDrivers.Driver driver = GpuDrivers.install(this, uri);
                SetupLog.log(logs, "GPU driver imported and selected: %s (%s) in %s",
                             driver.name, driver.library, driver.dir);
                runOnUiThread(() -> {
                    busy = false;
                    Toast.makeText(this,
                                   getString(R.string.launcher_gpu_imported, driver.name,
                                             driver.library), Toast.LENGTH_LONG).show();
                    refresh();
                });
            } catch (IOException | RuntimeException failure) {
                SetupLog.log(logs, failure, "GPU driver import failed: %s", failure.getMessage());
                runOnUiThread(() -> {
                    busy = false;
                    String detail = failure.getMessage() == null
                                    ? failure.getClass().getSimpleName() : failure.getMessage();
                    Toast.makeText(this, getString(R.string.launcher_gpu_import_failed, detail),
                                   Toast.LENGTH_LONG).show();
                    refresh();
                });
            }
        });
    }

    /** Applies a driver request written by the native in-game Options menu, if any. */
    private void applyGpuDriverRequest() {
        String outcome = GpuDrivers.applyPendingRequest(this);
        if (outcome == null) {
            return;
        }
        if (logs != null) {
            SetupLog.log(logs, "%s", outcome);
        }
        Toast.makeText(this, outcome, Toast.LENGTH_LONG).show();
        refreshGpuDriverRow();
    }

    private void checkGpuDriverSentinel() {
        String failed = GpuDrivers.fallbackIfNoFirstFrame(this);
        if (failed == null) {
            return;
        }
        SetupLog.log(logs, "GPU driver %s exited before its first presented frame (possible Android "
                     + "OS/gralloc ABI mismatch, e.g. Android 12+ Qualcomm drivers crash on Android 11); "
                     + "reverted to System Default. On Adreno 6xx/Android 11 use Turnip or System Default.",
                     failed);
        Toast.makeText(this, R.string.launcher_gpu_fallback, Toast.LENGTH_LONG).show();
        refreshGpuDriverRow();
    }

    // --- choosing the ISO ---

    private void pickIso() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try {
            startActivityForResult(intent, REQUEST_ISO);
        } catch (ActivityNotFoundException exception) {
            showFailure(getString(R.string.launcher_no_picker), exception);
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQUEST_GPU_DRIVER) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                importGpuDriver(data.getData());
            }
            return;
        }
        if (requestCode != REQUEST_ISO || resultCode != RESULT_OK || data == null
                || data.getData() == null) {
            return;  // the player backed out: nothing changed
        }
        installFrom(data.getData());
    }

    /** Extracts the picked image into WOB, then becomes ready to play. */
    private void installFrom(Uri iso) {
        if (busy) {
            return;
        }
        busy = true;
        SetupLog.log(logs, "ISO picked: %s", iso);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setButton(primaryButton, R.string.launcher_working, false);
        setButton(secondaryButton, R.string.launcher_working, false);
        progressBar.setVisibility(View.VISIBLE);
        progressBar.setIndeterminate(true);
        statusView.setText(getString(R.string.launcher_reading));

        worker.execute(() -> {
            try {
                String outcome = extractAndVerify(iso);
                runOnUiThread(() -> {
                    busy = false;
                    getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                    progressBar.setIndeterminate(false);
                    progressBar.setProgress(0);
                    Toast.makeText(this, outcome, Toast.LENGTH_LONG).show();
                    refresh();
                });
            } catch (IOException | RuntimeException failure) {
                SetupLog.log(logs, failure, "installation failed: %s", failure.getMessage());
                runOnUiThread(() -> {
                    busy = false;
                    getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                    progressBar.setIndeterminate(false);
                    progressBar.setProgress(0);
                    showFailure(failure.getMessage() == null
                                        ? failure.getClass().getSimpleName() : failure.getMessage(),
                                null);
                    refresh();
                });
            }
        });
    }

    private String extractAndVerify(Uri iso) throws IOException {
        File staging = Places.staging();
        deleteRecursively(staging);
        Path stagingPath = staging.toPath();
        // The picker hands over a file descriptor; a channel on it is what reads the image at
        // arbitrary positions, straight from where the player's ISO lies.
        try (ParcelFileDescriptor descriptor = getContentResolver().openFileDescriptor(iso, "r")) {
            if (descriptor == null) {
                throw new IOException(getString(R.string.launcher_cannot_open));
            }
            try (FileInputStream input = new FileInputStream(descriptor.getFileDescriptor());
                 FileChannel channel = input.getChannel()) {
                XboxIsoExtractor.Inspection inspection = XboxIsoExtractor.inspect(channel);
                final long total = inspection.totalBytes;  // what the interface shows while copying
                SetupLog.log(logs, "image read: %d files, %d MiB", inspection.entries.size(),
                             total / (1024 * 1024));
                long free = Places.root().getUsableSpace();
                if (free < total) {
                    throw new IOException(getString(R.string.launcher_no_space, total / (1024 * 1024),
                                                      free / (1024 * 1024)));
                }
                runOnUiThread(() -> {
                    progressBar.setIndeterminate(false);
                    statusView.setText(getString(R.string.launcher_extracting, total / (1024 * 1024)));
                });
                XboxIsoExtractor.extract(channel, inspection, stagingPath,
                                         (copied, bytes, file) -> {
                                             if (bytes <= 0) {
                                                 return;
                                             }
                                             int progress = (int) Math.min(1000, copied * 1000 / bytes);
                                             runOnUiThread(() -> {
                                                 progressBar.setProgress(progress);
                                                 statusView.setText(getString(
                                                         R.string.launcher_extracting_file, file,
                                                         copied / (1024 * 1024),
                                                         bytes / (1024 * 1024)));
                                             });
                                         });
            }
        }
        SetupLog.log(logs, "extracted into %s", staging.getAbsolutePath());
        String expected = expectedExecutableHash();
        String actual = sha256(stagingPath.resolve(XboxIsoExtractor.REQUIRED_FILE));
        if (expected != null) {
            runOnUiThread(() -> statusView.setText(getString(R.string.launcher_verifying)));
            SetupLog.log(logs, "executable SHA-256 %s (this build's %s)", actual, expected);
            if (!expected.equalsIgnoreCase(actual)) {
                deleteRecursively(staging);
                throw new IOException(getString(R.string.launcher_wrong_version, expected, actual));
            }
        } else {
            SetupLog.log(logs, "executable SHA-256 %s (this build recorded none to check against)",
                         actual);
        }
        File game = Places.game();
        deleteRecursively(game);
        Files.move(stagingPath, game.toPath());
        SetupLog.log(logs, "installed: %s", game.getAbsolutePath());
        return getString(R.string.launcher_installed, game.getAbsolutePath(),
                         expected == null ? getString(R.string.launcher_unverified)
                                          : getString(R.string.launcher_verified));
    }

    /**
     * The SHA-256 of the executable this APK's code was compiled from, or null when the build was
     * made without the game (then nothing can be checked, and there is no game code to run either).
     */
    private String expectedExecutableHash() {
        try (InputStream asset = getAssets().open(EXPECTED_HASH_ASSET)) {
            byte[] bytes = new byte[128];
            int read = asset.read(bytes);
            if (read <= 0) {
                return null;
            }
            String text = new String(bytes, 0, read).trim();
            int space = text.indexOf(' ');
            return (space < 0 ? text : text.substring(0, space)).toLowerCase(Locale.ROOT);
        } catch (IOException absent) {
            return null;
        }
    }

    private static String sha256(Path file) throws IOException {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException exception) {
            throw new IOException("SHA-256 is unavailable", exception);
        }
        try (InputStream in = Files.newInputStream(file)) {
            byte[] buffer = new byte[1024 * 1024];
            int read;
            while ((read = in.read(buffer)) != -1) {
                digest.update(buffer, 0, read);
            }
        }
        StringBuilder hex = new StringBuilder();
        for (byte b : digest.digest()) {
            hex.append(String.format(Locale.ROOT, "%02x", b));
        }
        return hex.toString();
    }

    private static void deleteRecursively(File file) throws IOException {
        if (!file.exists()) {
            return;
        }
        Files.walk(file.toPath())
             .sorted(java.util.Comparator.reverseOrder())
             .forEach(path -> {
                 try {
                     Files.delete(path);
                 } catch (IOException exception) {
                     throw new RuntimeException(exception);
                 }
             });
    }

    // --- the game ---

    private void startGame() {
        prefs.edit().putBoolean(KEY_GAME_RUNNING, true).putLong(KEY_GAME_STARTED_AT,
                                                               System.currentTimeMillis()).apply();
        String gpuId = GpuDrivers.selectedId(this);
        String gpuLabel = "System Default";
        try {
            GpuDrivers.beginBoot(this);
            if (gpuId != null) {
                gpuLabel = GpuDrivers.selectedName(this) + " (" + gpuId + ")";
            }
        } catch (IOException | RuntimeException failure) {
            SetupLog.log(logs, failure, "GPU driver boot sentinel failed: %s", failure.getMessage());
            GpuDrivers.selectSystemDefault(this);
            gpuId = null;
            gpuLabel = "System Default (sentinel setup failed)";
        }
        SetupLog.log(logs, "starting the game (root %s, game %s, libraries %s, gpu driver %s)",
                     Places.root().getAbsolutePath(), Places.game().getAbsolutePath(),
                     getApplicationInfo().nativeLibraryDir, gpuLabel);
        startActivity(new Intent(this, MainActivity.class));
    }

    /** Back from the game: it exited, cleanly or not. Its log is copied before anything else. */
    private void onGameReturned(boolean wasAutoLaunched) {
        long started = prefs.getLong(KEY_GAME_STARTED_AT, System.currentTimeMillis());
        prefs.edit().remove(KEY_GAME_RUNNING).remove(KEY_GAME_STARTED_AT)
                .remove(KEY_AUTO_LAUNCH_PENDING).apply();
        long seconds = Math.max(0, (System.currentTimeMillis() - started) / 1000);
        if (logs == null && Places.hasAccess(this)) {
            openFolders();
        }
        if (logs == null) {
            return;
        }
        SetupLog.log(logs, "the game exited after %d s", seconds);
        worker.execute(() -> {
            File snapshot = SetupLog.snapshotLogcat(logs);
            boolean crashed = snapshot != null && mentionsCrash(snapshot, started);
            SetupLog.log(logs, crashed ? "the game's log shows a crash" : "no crash in the game's log");
            String lastError = crashed ? null : lastErrorLine(logs);
            if (lastError != null) {
                SetupLog.log(logs, "the game's own log ends with: %s", lastError);
            }
            boolean failed = crashed || lastError != null;
            String message;
            if (lastError != null) {
                message = getString(R.string.launcher_game_error, lastError, logs.getAbsolutePath());
            } else {
                message = crashed ? getString(R.string.launcher_game_crashed, logs.getAbsolutePath())
                                  : getString(R.string.launcher_game_closed, logs.getAbsolutePath());
            }
            runOnUiThread(() -> {
                if (wasAutoLaunched && failed) {
                    disableSkipLauncher(crashed ? "game crashed" : "game stopped with an error");
                }
                Toast.makeText(this, message, Toast.LENGTH_LONG).show();
                if (wasAutoLaunched && !failed && isSkipLauncherEnabled()) {
                    finish();
                } else {
                    ensureInterface();
                    checkGpuDriverSentinel();
                    applyGpuDriverRequest();
                    refresh();
                }
            });
        });
    }

    /**
     * The last error of the newest game log in the logs folder (the game's own log, named after the
     * game, not launcher.log), so the player sees why it stopped without opening the file: "modules
     * failed: ..." rather than "exited after 1 s". Null when there is no such log or no error in it.
     */
    private static String lastErrorLine(File logsFolder) {
        File newest = null;
        File[] files = logsFolder.listFiles();
        if (files == null) {
            return null;
        }
        for (File file : files) {
            String name = file.getName();
            if (!name.endsWith(".log") || name.equals(SetupLog.FILE_NAME)) {
                continue;
            }
            if (newest == null || file.lastModified() > newest.lastModified()) {
                newest = file;
            }
        }
        if (newest == null) {
            return null;
        }
        String lastError = null;
        int nonEmptyLines = 0;
        int lastErrorAt = -1;
        try {
            // The game's lines look like "2026-12-02 01:12:52.029 E core  t26160 modules failed: ...".
            java.util.regex.Pattern error =
                    java.util.regex.Pattern.compile("^\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}:\\d{2}\\.\\d{3} E +\\S+ +\\S+ (.*)$");
            for (String line : Files.readAllLines(newest.toPath(), StandardCharsets.ISO_8859_1)) {
                String trimmed = line.trim();
                if (trimmed.isEmpty()) {
                    continue;
                }
                nonEmptyLines++;
                java.util.regex.Matcher match = error.matcher(trimmed);
                if (match.matches()) {
                    String message = match.group(1).trim();
                    if (!message.isEmpty()) {
                        lastError = message;
                        lastErrorAt = nonEmptyLines;
                    }
                }
            }
        } catch (IOException | RuntimeException ignored) {
            // Unreadable: nothing to show.
        }
        if (lastError == null) {
            return null;
        }
        // Only a trailing error is the reason the game stopped. A successful run can log a
        // non-fatal error early (for example a guarded stock-Adreno PSO skip) and keep running.
        if (nonEmptyLines - lastErrorAt > 12) {
            return null;
        }
        return lastError.length() > 160 ? lastError.substring(0, 160) + "..." : lastError;
    }

    /**
     * Parses the leading {@code MM-DD HH:MM:SS.mmm} threadtime timestamp from a logcat line
     * relative to {@code referenceMs}, returning -1 when absent or unparseable.
     */
    private static long parseLogcatTimestampMs(String line, long referenceMs) {
        if (line.length() < 18 || line.charAt(2) != '-' || line.charAt(5) != ' '
                || line.charAt(8) != ':' || line.charAt(11) != ':' || line.charAt(14) != '.') {
            return -1L;
        }
        try {
            int month = Integer.parseInt(line.substring(0, 2));
            int day = Integer.parseInt(line.substring(3, 5));
            int hour = Integer.parseInt(line.substring(6, 8));
            int minute = Integer.parseInt(line.substring(9, 11));
            int second = Integer.parseInt(line.substring(12, 14));
            int millis = Integer.parseInt(line.substring(15, 18));
            if (month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23
                    || minute < 0 || minute > 59 || second < 0 || second > 59) {
                return -1L;
            }
            java.util.Calendar cal = java.util.Calendar.getInstance();
            cal.setTimeInMillis(referenceMs);
            int year = cal.get(java.util.Calendar.YEAR);
            cal.set(year, month - 1, day, hour, minute, second);
            cal.set(java.util.Calendar.MILLISECOND, millis);
            long ts = cal.getTimeInMillis();
            // Handle late-December logcat lines read just after a Jan 1 rollover.
            if (ts > referenceMs + 7L * 24L * 3600L * 1000L) {
                cal.set(java.util.Calendar.YEAR, year - 1);
                ts = cal.getTimeInMillis();
            }
            return ts;
        } catch (NumberFormatException ignored) {
            return -1L;
        }
    }

    /** Whether the device's log names a fatal signal or an abort belonging to our app process. */
    private static boolean mentionsCrash(File logcat, long startedAtMs) {
        try {
            // ISO-8859-1 never fails on a byte: a log can hold anything, and it must still be read.
            // Ignore unrelated system/app_process64 aborts (e.g. dalvik-cache permission errors
            // left in logcat from earlier runs) AND ignore stale crash blocks left in the ring
            // buffer from before this launch started (with 2 s clock slack). Only inspect lines
            // belonging to the crash block itself (libc / DEBUG) so subsequent unrelated lines
            // (e.g. ViewRootImplStubImpl naming MainActivity) never trigger a false crash banner.
            final long cutoffMs = startedAtMs > 2000L ? startedAtMs - 2000L : 0L;
            boolean inCrashBlock = false;
            boolean skipBlock = false;
            int blockLines = 0;
            for (String line : Files.readAllLines(logcat.toPath(), StandardCharsets.ISO_8859_1)) {
                if (line.contains("WoSCrash")) {
                    long ts = parseLogcatTimestampMs(line, startedAtMs);
                    if (ts < 0L || ts >= cutoffMs) {
                        return true;
                    }
                    continue;
                }
                if (line.contains("Fatal signal") || line.contains("*** *** ***")
                        || line.contains("Abort message:")) {
                    long ts = parseLogcatTimestampMs(line, startedAtMs);
                    inCrashBlock = true;
                    skipBlock = line.contains("(app_process64)")
                            || line.contains("dalvik-cache ownership")
                            || (cutoffMs > 0L && ts >= 0L && ts < cutoffMs);
                    blockLines = 0;
                } else if (inCrashBlock && !line.contains(" F DEBUG") && !line.contains(" F libc")) {
                    inCrashBlock = false;
                    skipBlock = false;
                    continue;
                }
                if (inCrashBlock && !skipBlock) {
                    if (line.contains("Cmdline: /system/bin/app_process64")
                            || line.contains("dalvik-cache ownership")) {
                        skipBlock = true;
                        continue;
                    }
                    if (line.contains("io.github.nazatric.wos") || line.contains("libmain.so")
                            || line.contains("librex") || line.contains("MainActivity")) {
                        return true;
                    }
                    if (++blockLines > 40) {
                        inCrashBlock = false;
                        skipBlock = false;
                    }
                }
            }
        } catch (IOException | RuntimeException ignored) {
            // Unreadable: treated as no crash found.
        }
        return false;
    }

    private void showFailure(String message, Throwable cause) {
        if (cause != null) {
            SetupLog.log(logs, cause, "%s", message);
        } else {
            SetupLog.log(logs, "failure: %s", message);
        }
        Toast.makeText(this, message, Toast.LENGTH_LONG).show();
    }
}
