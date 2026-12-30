package io.github.nazatric.wos;

import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.Settings;

import java.io.File;
import java.io.IOException;

/**
 * Where everything lives: one folder in shared storage the player can see with a file manager.
 *
 * <pre>
 * Internal storage/WOB/
 *   game/           the extracted ISO (default.xex at its top level)
 *   game-partial/   an extraction in progress; renamed to game/ when complete
 *   LOGS/           the game's log, launcher.log, logcat.txt
 *   mods/           player-installed texture/suit mods (.wosmod or extracted folders)
 *   wos.toml        the game's settings
 * </pre>
 *
 * <p>Android 11 and later need "all files access" for an app to use paths in shared storage; the
 * launcher asks for it on first start and creates the folder once it is granted. Older versions
 * need the read/write storage permissions instead.
 */
final class Places {
    static final String ROOT_FOLDER = "WOB";
    static final String GAME_FOLDER = "game";
    static final String STAGING_FOLDER = "game-partial";
    static final String LOGS_FOLDER = "LOGS";
    static final String MODS_FOLDER = "mods";

    private Places() {}

    @SuppressWarnings("deprecation")
    static File root() {
        return new File(Environment.getExternalStorageDirectory(), ROOT_FOLDER);
    }

    static File game() {
        return new File(root(), GAME_FOLDER);
    }

    static File staging() {
        return new File(root(), STAGING_FOLDER);
    }

    static File logs() {
        return new File(root(), LOGS_FOLDER);
    }

    static File mods() {
        return new File(root(), MODS_FOLDER);
    }

    static boolean hasExecutable(File folder) {
        return new File(folder, XboxIsoExtractor.REQUIRED_FILE).isFile();
    }

    /** Whether the app may create and use the folder. */
    static boolean hasAccess(Context context) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            String[] needed = {"android.permission.READ_EXTERNAL_STORAGE",
                               "android.permission.WRITE_EXTERNAL_STORAGE"};
            for (String permission : needed) {
                if (context.checkSelfPermission(permission) != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                    return false;
                }
            }
            return true;
        }
        return Environment.isExternalStorageManager();
    }

    /** The settings page that grants all files access to this app. */
    static Intent accessSettingsIntent(Context context) {
        Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
        intent.setData(Uri.parse("package:" + context.getPackageName()));
        return intent;
    }

    static Intent accessSettingsFallbackIntent() {
        return new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
    }

    /** The permissions to request on Android 8 to 10, where all files access does not exist. */
    static final String[] LEGACY_PERMISSIONS = {"android.permission.READ_EXTERNAL_STORAGE",
                                                "android.permission.WRITE_EXTERNAL_STORAGE"};

    /** Creates the root, LOGS, and mods folders; the game folder appears with the first extraction. */
    static void ensureFolders() throws IOException {
        File root = root();
        if (!root.isDirectory() && !root.mkdirs() && !root.isDirectory()) {
            throw new IOException("Could not create " + root.getAbsolutePath());
        }
        File logs = logs();
        if (!logs.isDirectory() && !logs.mkdirs() && !logs.isDirectory()) {
            throw new IOException("Could not create " + logs.getAbsolutePath());
        }
        File mods = mods();
        if (!mods.isDirectory() && !mods.mkdirs() && !mods.isDirectory()) {
            throw new IOException("Could not create " + mods.getAbsolutePath());
        }
    }
}
