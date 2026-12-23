package io.github.nazatric.wos;

import android.content.Context;
import android.content.SharedPreferences;
import android.net.Uri;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Rootless custom Vulkan GPU drivers on Android, imported from user-supplied .zip packages.
 *
 * <p>Everything lives in the app's internal files folder, never on shared storage, because
 * Android's linker only lets a driver be dlopen()ed from an app-private directory:
 * {@code filesDir/gpu_drivers/<id>/<library.so>}. The launcher passes the selected driver's
 * folder, library name, nativeLibraryDir (holding the libadrenotools hook libraries) and a
 * writable temp folder to the game process, which loads it through libadrenotools before
 * volkInitialize(). A boot sentinel detects a driver that crashes before presenting a frame and
 * reverts the selection to System Default on the next return to the launcher.
 */
final class GpuDrivers {
    private static final String PREFS = "gpu_drivers";
    private static final String KEY_ID = "selected_id";
    private static final String KEY_NAME = "selected_name";
    private static final String KEY_LIBRARY = "selected_library";
    private static final String META = "meta.json";
    private static final long MAX_ARCHIVE_BYTES = 512L * 1024L * 1024L;

    static final class Driver {
        final String id;
        final String name;
        final String library;
        final String dir;

        Driver(String id, String name, String library, String dir) {
            this.id = id;
            this.name = name;
            this.library = library;
            this.dir = dir;
        }
    }

    private GpuDrivers() {}

    static File rootDir(Context context) {
        return new File(context.getFilesDir(), "gpu_drivers");
    }

    static File tmpDir(Context context) {
        return new File(rootDir(context), "tmp");
    }

    static File pendingFile(Context context) {
        return new File(rootDir(context), ".pending");
    }

    static File presentedFile(Context context) {
        return new File(rootDir(context), ".presented");
    }

    private static SharedPreferences prefs(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static String selectedId(Context context) {
        String id = prefs(context).getString(KEY_ID, "");
        return id.isEmpty() ? null : id;
    }

    static String selectedName(Context context) {
        return prefs(context).getString(KEY_NAME, "Custom driver");
    }

    static String selectedLibrary(Context context) {
        String library = prefs(context).getString(KEY_LIBRARY, "");
        return library.isEmpty() ? null : library;
    }

    /** The selected driver's internal folder, or null when System Default is active. */
    static File selectedDir(Context context) {
        String id = selectedId(context);
        if (id == null) {
            return null;
        }
        File dir = new File(rootDir(context), id);
        return dir.isDirectory() ? dir : null;
    }

    static void selectSystemDefault(Context context) {
        prefs(context).edit().remove(KEY_ID).remove(KEY_NAME).remove(KEY_LIBRARY).apply();
    }

    static void removeSelected(Context context) {
        File dir = selectedDir(context);
        if (dir != null) {
            deleteRecursively(dir);
        }
        selectSystemDefault(context);
    }

    /** Marks the start of a game process using the selected custom driver. */
    static void beginBoot(Context context) throws IOException {
        File root = rootDir(context);
        if (!root.isDirectory() && !root.mkdirs()) {
            throw new IOException("could not create " + root.getAbsolutePath());
        }
        File presented = presentedFile(context);
        if (presented.exists() && !presented.delete()) {
            throw new IOException("could not reset " + presented.getAbsolutePath());
        }
        File pending = pendingFile(context);
        String id = selectedId(context);
        if (id == null) {
            if (pending.exists()) {
                pending.delete();
            }
            return;
        }
        Files.write(pending.toPath(), id.getBytes(StandardCharsets.UTF_8));
    }

    /**
     * Returns the id of a custom driver that exited without presenting a first frame (and has
     * now been reverted to System Default), or null when a driver presented or none was pending.
     */
    static String fallbackIfNoFirstFrame(Context context) {
        File pending = pendingFile(context);
        if (!pending.isFile()) {
            return null;
        }
        String id = "?";
        try {
            id = new String(Files.readAllBytes(pending.toPath()), StandardCharsets.UTF_8).trim();
        } catch (IOException | RuntimeException ignored) {
            // Still revert: an unreadable pending marker means an unclean boot.
        }
        File presented = presentedFile(context);
        boolean ok = presented.isFile();
        pending.delete();
        if (ok) {
            return null;
        }
        presented.delete();
        selectSystemDefault(context);
        return id.isEmpty() ? "?" : id;
    }

    static File requestFile(Context context) {
        return new File(rootDir(context), ".request");
    }

    /** Shared drop folder where players place driver .zip archives or folders. */
    static File inboxDir() {
        return new File(Places.root(), "GPU Drivers");
    }

    /**
     * Consumes the pending driver request written by the native Options menu. Returns a message
     * for the log/toast, or null when there was nothing to apply.
     */
    static String applyPendingRequest(Context context) {
        File request = requestFile(context);
        if (!request.isFile()) {
            return null;
        }
        List<String> lines;
        try {
            lines = Files.readAllLines(request.toPath(), StandardCharsets.UTF_8);
        } catch (IOException | RuntimeException failure) {
            request.delete();
            selectSystemDefault(context);
            return "GPU driver request could not be read; kept System Default";
        }
        request.delete();
        String mode = lines.isEmpty() ? "" : lines.get(0).trim();
        if (mode.equals("system")) {
            selectSystemDefault(context);
            return "GPU driver: switched to System Default";
        }
        if (!mode.equals("import") || lines.size() < 3) {
            selectSystemDefault(context);
            return "GPU driver request was invalid; kept System Default";
        }
        String kind = lines.get(1).trim();
        String name = lines.get(2).trim();
        if (!(kind.equals("zip") || kind.equals("dir")) || name.isEmpty()
                || name.contains("/") || name.contains("\\") || name.equals(".")
                || name.equals("..")) {
            selectSystemDefault(context);
            return "GPU driver request path was invalid; kept System Default";
        }
        File inbox = inboxDir();
        File source = new File(inbox, name);
        try {
            String canonicalInbox = inbox.getCanonicalPath();
            String canonicalSource = source.getCanonicalPath();
            if (!canonicalSource.startsWith(canonicalInbox + File.separator)) {
                throw new IOException("driver is not inside the GPU Drivers folder");
            }
            if (kind.equals("zip") && !source.isFile()) {
                throw new IOException("driver archive not found: " + name);
            }
            if (kind.equals("dir") && !source.isDirectory()) {
                throw new IOException("driver folder not found: " + name);
            }
            Driver driver = installInbox(context, source);
            return "GPU driver selected: " + driver.name + " (" + driver.library + ")";
        } catch (IOException | RuntimeException failure) {
            selectSystemDefault(context);
            String detail = failure.getMessage() == null
                    ? failure.getClass().getSimpleName() : failure.getMessage();
            return "GPU driver package not compatible (" + name + "): " + detail
                    + "; kept System Default";
        }
    }

    /** Extracts a driver .zip into internal storage and selects it. */
    static Driver install(Context context, Uri uri) throws IOException {
        File root = rootDir(context);
        ensureRoot(root);
        String id = "driver_" + System.currentTimeMillis();
        File staging = new File(root, ".import_" + id);
        deleteRecursively(staging);
        if (!staging.mkdirs()) {
            throw new IOException("could not create " + staging.getAbsolutePath());
        }
        try {
            extractZip(context, uri, staging);
            return finalizeInstall(context, root, staging, id, fallbackName(uri));
        } catch (IOException | RuntimeException failure) {
            deleteRecursively(staging);
            deleteRecursively(new File(root, id));
            throw failure;
        } finally {
            deleteRecursively(staging);
        }
    }

    /** Imports a driver archive or folder dropped into WOB/GPU Drivers/ and selects it. */
    static Driver installInbox(Context context, File source) throws IOException {
        File root = rootDir(context);
        ensureRoot(root);
        String id = "driver_" + System.currentTimeMillis();
        File staging = new File(root, ".import_" + id);
        deleteRecursively(staging);
        if (!staging.mkdirs()) {
            throw new IOException("could not create " + staging.getAbsolutePath());
        }
        try {
            if (source.isDirectory()) {
                copyDirectory(source, staging);
            } else {
                try (InputStream raw = new FileInputStream(source)) {
                    extractZipStream(new BufferedInputStream(raw), staging);
                }
            }
            return finalizeInstall(context, root, staging, id, source.getName());
        } catch (IOException | RuntimeException failure) {
            deleteRecursively(staging);
            deleteRecursively(new File(root, id));
            throw failure;
        } finally {
            deleteRecursively(staging);
        }
    }

    private static void ensureRoot(File root) throws IOException {
        if (!root.isDirectory() && !root.mkdirs()) {
            throw new IOException("could not create " + root.getAbsolutePath());
        }
    }

    private static String fallbackName(Uri uri) {
        String fallback = uri.getLastPathSegment();
        if (fallback == null || fallback.isEmpty()) {
            fallback = "Custom driver";
        }
        int slash = fallback.lastIndexOf('/');
        if (slash >= 0) {
            fallback = fallback.substring(slash + 1);
        }
        if (fallback.toLowerCase(Locale.ROOT).endsWith(".zip")) {
            fallback = fallback.substring(0, fallback.length() - 4);
        }
        return fallback.isEmpty() ? "Custom driver" : fallback;
    }

    private static Driver finalizeInstall(Context context, File root, File staging, String id,
                                          String fallbackName) throws IOException {
        File metaFile = findMeta(staging);
        String metaJson = metaFile != null ? readText(metaFile, 1024 * 1024) : "";
        String name = jsonString(metaJson, "name");
        String libraryName = jsonString(metaJson, "libraryName");
        if (name == null || name.trim().isEmpty()) {
            name = fallbackName == null ? "" : fallbackName.trim();
            if (name.toLowerCase(Locale.ROOT).endsWith(".zip")) {
                name = name.substring(0, name.length() - 4);
            }
            if (name.isEmpty()) {
                name = "Custom driver";
            }
        }
        List<File> libraries = new ArrayList<>();
        findFiles(staging, ".so", libraries);
        File library = chooseLibrary(libraries, libraryName);
        if (library == null) {
            throw new IOException("the package contains no arm64 .so Vulkan driver");
        }
        verifyArm64Library(library);
        String libraryBase = library.getName();
        File sourceDir = library.getParentFile();
        if (sourceDir == null) {
            throw new IOException("invalid driver library path");
        }

        File finalDir = new File(root, id);
        if (!finalDir.mkdirs()) {
            throw new IOException("could not create " + finalDir.getAbsolutePath());
        }
        boolean copiedLibrary = false;
        File[] contents = sourceDir.listFiles();
        if (contents != null) {
            for (File file : contents) {
                if (!file.isFile()) {
                    continue;
                }
                File target = new File(finalDir, file.getName());
                Files.copy(file.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING);
                if (target.getName().equals(libraryBase)) {
                    copiedLibrary = true;
                }
            }
        }
        if (!copiedLibrary) {
            Files.copy(library.toPath(), new File(finalDir, libraryBase).toPath(),
                       StandardCopyOption.REPLACE_EXISTING);
        }
        if (metaFile != null && metaFile.isFile()) {
            File targetMeta = new File(finalDir, META);
            if (!targetMeta.exists()) {
                Files.copy(metaFile.toPath(), targetMeta.toPath(),
                           StandardCopyOption.REPLACE_EXISTING);
            }
        }
        Driver driver = new Driver(id, name.trim(), libraryBase, finalDir.getAbsolutePath());
        prefs(context).edit().putString(KEY_ID, driver.id)
                .putString(KEY_NAME, driver.name)
                .putString(KEY_LIBRARY, driver.library)
                .apply();
        return driver;
    }

    private static void copyDirectory(File source, File target) throws IOException {
        File[] files = source.listFiles();
        if (files == null) {
            return;
        }
        for (File file : files) {
            if (file.getName().equals(".request")) {
                continue;
            }
            File dest = new File(target, file.getName());
            if (file.isDirectory()) {
                if (!dest.mkdirs()) {
                    throw new IOException("could not create " + dest.getAbsolutePath());
                }
                copyDirectory(file, dest);
            } else if (file.isFile()) {
                try (InputStream in = new FileInputStream(file);
                     FileOutputStream out = new FileOutputStream(dest)) {
                    byte[] buffer = new byte[64 * 1024];
                    int read;
                    while ((read = in.read(buffer)) > 0) {
                        out.write(buffer, 0, read);
                    }
                }
            }
        }
    }

    private static void extractZip(Context context, Uri uri, File staging) throws IOException {
        InputStream raw = context.getContentResolver().openInputStream(uri);
        if (raw == null) {
            throw new IOException("could not open the driver archive");
        }
        try (InputStream input = new BufferedInputStream(raw)) {
            extractZipStream(input, staging);
        }
    }

    private static void extractZipStream(InputStream input, File staging) throws IOException {
        long total = 0;
        int entries = 0;
        String rootCanonical = staging.getCanonicalPath();
        try (ZipInputStream zip = new ZipInputStream(input)) {
            ZipEntry entry;
            byte[] buffer = new byte[64 * 1024];
            while ((entry = zip.getNextEntry()) != null) {
                entries++;
                if (entries > 4096) {
                    throw new IOException("archive has too many entries");
                }
                String name = entry.getName().replace('\\', '/');
                while (name.startsWith("/")) {
                    name = name.substring(1);
                }
                if (name.isEmpty()) {
                    continue;
                }
                File target = new File(staging, name);
                String canonical = target.getCanonicalPath();
                if (!canonical.startsWith(rootCanonical + File.separator)) {
                    throw new IOException("unsafe archive path: " + entry.getName());
                }
                if (entry.isDirectory()) {
                    if (!target.isDirectory() && !target.mkdirs()) {
                        throw new IOException("could not create " + target.getAbsolutePath());
                    }
                    continue;
                }
                File parent = target.getParentFile();
                if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
                    throw new IOException("could not create " + parent.getAbsolutePath());
                }
                try (FileOutputStream out = new FileOutputStream(target)) {
                    int read;
                    while ((read = zip.read(buffer)) > 0) {
                        total += read;
                        if (total > MAX_ARCHIVE_BYTES) {
                            throw new IOException("archive is larger than 512 MiB");
                        }
                        out.write(buffer, 0, read);
                    }
                }
            }
        }
        if (entries == 0) {
            throw new IOException("the archive is empty");
        }
    }

    private static File findMeta(File dir) {
        File rootMeta = new File(dir, META);
        if (rootMeta.isFile()) {
            return rootMeta;
        }
        List<File> found = new ArrayList<>();
        findFiles(dir, META, found);
        return found.isEmpty() ? null : found.get(0);
    }

    private static void findFiles(File dir, String suffix, List<File> out) {
        File[] files = dir.listFiles();
        if (files == null) {
            return;
        }
        for (File file : files) {
            if (file.isDirectory()) {
                findFiles(file, suffix, out);
            } else if (file.isFile() && file.getName().endsWith(suffix)) {
                out.add(file);
            }
        }
    }

    private static File chooseLibrary(List<File> libraries, String libraryName) {
        if (libraries.isEmpty()) {
            return null;
        }
        if (libraryName != null && !libraryName.trim().isEmpty()) {
            String wanted = new File(libraryName.trim()).getName();
            for (File file : libraries) {
                if (file.getName().equals(wanted)) {
                    return file;
                }
            }
            for (File file : libraries) {
                if (file.getName().equals(libraryName.trim())) {
                    return file;
                }
            }
        }
        for (File file : libraries) {
            String lower = file.getName().toLowerCase(Locale.ROOT);
            if (lower.contains("vulkan")) {
                return file;
            }
        }
        return libraries.get(0);
    }

    private static void verifyArm64Library(File file) throws IOException {
        byte[] header = new byte[20];
        int read = 0;
        try (InputStream in = new FileInputStream(file)) {
            while (read < header.length) {
                int count = in.read(header, read, header.length - read);
                if (count < 0) {
                    break;
                }
                read += count;
            }
        }
        if (read < 20 || (header[0] & 0xFF) != 0x7F || header[1] != 'E' || header[2] != 'L'
                || header[3] != 'F') {
            throw new IOException(file.getName() + " is not an ELF shared library");
        }
        if (header[4] != 2 || header[5] != 1) {
            throw new IOException(file.getName() + " is not a 64-bit little-endian ELF library");
        }
        int machine = (header[18] & 0xFF) | ((header[19] & 0xFF) << 8);
        if (machine != 0xB7) {
            throw new IOException(file.getName() + " is not an arm64-v8a (AArch64) library");
        }
    }

    private static String readText(File file, int maxBytes) throws IOException {
        long size = file.length();
        if (size > maxBytes) {
            throw new IOException("meta.json is too large");
        }
        return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
    }

    private static String jsonString(String json, String key) {
        if (json == null || json.isEmpty()) {
            return null;
        }
        Pattern pattern = Pattern.compile(
                "\"" + Pattern.quote(key) + "\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"");
        Matcher matcher = pattern.matcher(json);
        if (!matcher.find()) {
            return null;
        }
        String value = matcher.group(1);
        StringBuilder out = new StringBuilder(value.length());
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c == '\\' && i + 1 < value.length()) {
                char next = value.charAt(++i);
                switch (next) {
                    case 'n': out.append('\n'); break;
                    case 'r': out.append('\r'); break;
                    case 't': out.append('\t'); break;
                    case '"': out.append('"'); break;
                    case '\\': out.append('\\'); break;
                    case '/': out.append('/'); break;
                    default: out.append(next); break;
                }
            } else {
                out.append(c);
            }
        }
        return out.toString();
    }

    private static void deleteRecursively(File file) {
        if (file == null || !file.exists()) {
            return;
        }
        File[] files = file.listFiles();
        if (files != null) {
            for (File child : files) {
                deleteRecursively(child);
            }
        }
        file.delete();
    }
}
