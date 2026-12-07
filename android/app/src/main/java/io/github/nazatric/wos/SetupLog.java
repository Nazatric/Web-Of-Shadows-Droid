package io.github.nazatric.wos;

import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * The launcher's own log: WOB/LOGS/launcher.log, one line per event with its time, so a player
 * can send it with a file manager. Nothing here throws: logging must never be what stops setup.
 *
 * <p>{@link #snapshotLogcat(File)} copies what the device logged for this app into
 * WOB/LOGS/logcat.txt; after the game's process dies, that holds the crash's signal and
 * backtrace.
 */
final class SetupLog {
    static final String FILE_NAME = "launcher.log";
    static final String LOGCAT_NAME = "logcat.txt";
    private static final String TAG = "WoSLauncher";

    private SetupLog() {}

    private static File logFile(File logsFolder) {
        return new File(logsFolder, SetupLog.FILE_NAME);
    }

    static void log(File logsFolder, String format, Object... args) {
        String line = new SimpleDateFormat("MM-dd HH:mm:ss.SSS", Locale.ROOT).format(new Date())
                + " " + String.format(Locale.ROOT, format, args) + "\n";
        Log.i(TAG, line.trim());
        if (logsFolder == null) {
            return;
        }
        try {
            Files.write(logFile(logsFolder).toPath(), line.getBytes(StandardCharsets.UTF_8),
                        StandardOpenOption.CREATE, StandardOpenOption.APPEND);
        } catch (IOException | RuntimeException ignored) {
            // The folder may be gone or not yet created: the line is in logcat at least.
        }
    }

    static void log(File logsFolder, Throwable failure, String format, Object... args) {
        StringWriter trace = new StringWriter();
        failure.printStackTrace(new PrintWriter(trace));
        // The message is formatted first, then passed as data: a '%' in it is never a specifier.
        log(logsFolder, "%s%n%s", String.format(Locale.ROOT, format, args), trace.toString().trim());
    }

    /** A new log starts at each launcher launch; earlier ones are kept as launcher.log.1. */
    static void rotate(File logsFolder) {
        File current = logFile(logsFolder);
        File previous = new File(logsFolder, FILE_NAME + ".1");
        try {
            if (previous.exists()) {
                Files.delete(previous.toPath());
            }
            if (current.exists()) {
                Files.move(current.toPath(), previous.toPath());
            }
        } catch (IOException ignored) {
            // Not fatal: the log continues in the existing file.
        }
    }

    /**
     * Writes the device's log for this app to logcat.txt (replacing the previous snapshot).
     *
     * @return The file, or null when logcat could not be read.
     */
    static File snapshotLogcat(File logsFolder) {
        File target = new File(logsFolder, LOGCAT_NAME);
        File partial = new File(logsFolder, LOGCAT_NAME + ".part");
        try {
            Process logcat = new ProcessBuilder("logcat", "-d", "-v", "threadtime")
                    .redirectErrorStream(true).start();
            long bytes;
            try (InputStream in = logcat.getInputStream();
                 OutputStream out = new FileOutputStream(partial)) {
                byte[] buffer = new byte[64 * 1024];
                bytes = 0;
                int read;
                while ((read = in.read(buffer)) != -1) {
                    out.write(buffer, 0, read);
                    bytes += read;
                }
            }
            int status = logcat.waitFor();
            if (status != 0 || bytes == 0) {
                throw new IOException("logcat exited with " + status + " after " + bytes + " bytes");
            }
            Files.move(partial.toPath(), target.toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
            log(logsFolder, "logcat snapshot: %d bytes -> %s", bytes, target.getAbsolutePath());
            return target;
        } catch (IOException | InterruptedException failure) {
            log(logsFolder, failure, "logcat snapshot failed: %s", failure.getMessage());
            partial.delete();
            return null;
        }
    }
}
