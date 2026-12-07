package io.github.nazatric.wos;

import java.io.EOFException;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;

/**
 * Reads an Xbox 360 disc image (XDVDFS, also called GDFX) and copies its files out.
 *
 * <p>The player picks their own ISO with the system file picker; the game is the files on that
 * disc, so the port extracts them into the app's private storage once and runs from there. The
 * layout is the documented one: 2048 byte sectors, a volume descriptor 32 sectors into the game
 * partition holding the root directory's sector and size, and directory entries of a 14 byte
 * header followed by the name, whose left and right fields address sibling entries in the same
 * table (in units of 4 bytes). A disc image carries a video partition of varying size before the
 * game partition, which is why the descriptor is looked for at the offsets the known layouts use.
 *
 * <p>This class is plain Java (no Android types) so its reading is tested on a desktop JVM by
 * {@code XboxIsoExtractorTest}, which builds images of its own.
 */
final class XboxIsoExtractor {
    /** One disc sector. Every offset in the descriptor and the directory entries is in sectors. */
    private static final int SECTOR_SIZE = 2048;
    /** The descriptor sits this many sectors into the game partition. */
    private static final int DESCRIPTOR_SECTOR = 32;
    private static final byte[] DESCRIPTOR_MAGIC =
            "MICROSOFT*XBOX*MEDIA".getBytes(StandardCharsets.US_ASCII);
    /** Inside the descriptor: the root directory's sector, then its size. */
    private static final int ROOT_SECTOR_OFFSET = 20;
    /**
     * Where the game partition starts in the images tools produce: a bare image, the two Xbox 360
     * layouts (XGD2, XGD3) with their video partitions, and the two GOD/converted layouts.
     */
    private static final long[] PARTITION_OFFSETS = {
        0x00000000L, 0x0000FB20L, 0x00020600L, 0x02080000L, 0x0FD90000L
    };
    /** When no known offset matches, the descriptor is searched this far into the image. */
    private static final long SCAN_LIMIT = 8L * 1024 * 1024;
    private static final int ENTRY_HEADER_SIZE = 14;
    private static final int MAX_NAME_LENGTH = 240;
    private static final int DIRECTORY_ATTRIBUTE = 0x10;
    private static final int MAX_ENTRIES = 500_000;
    private static final int COPY_BUFFER_SIZE = 4 * 1024 * 1024;

    /** The executable a game image holds at its root. */
    static final String REQUIRED_FILE = "default.xex";

    /** A file to copy: its path inside the game, and where its bytes are in the image. */
    static final class Entry {
        final String path;
        final long offset;
        final long size;

        Entry(String path, long offset, long size) {
            this.path = path;
            this.offset = offset;
            this.size = size;
        }
    }

    /** What an image holds: every file that would be extracted, and how much that is. */
    static final class Inspection {
        final List<Entry> entries;
        final long totalBytes;

        Inspection(List<Entry> entries, long totalBytes) {
            this.entries = entries;
            this.totalBytes = totalBytes;
        }

        boolean holds(String path) {
            for (Entry entry : entries) {
                if (entry.path.equalsIgnoreCase(path)) {
                    return true;
                }
            }
            return false;
        }
    }

    /** Extraction progress: the bytes written so far, and the file being written. */
    interface ProgressListener {
        void onProgress(long copiedBytes, long totalBytes, String currentFile);
    }

    /** A directory entry still to visit: which table it is in, where in that table, and its path. */
    private static final class Node {
        final long table;
        final long offset;
        final String prefix;

        Node(long table, long offset, String prefix) {
            this.table = table;
            this.offset = offset;
            this.prefix = prefix;
        }
    }

    private XboxIsoExtractor() {}

    /**
     * Reads the image's directory tree without writing anything, so the caller can tell the player
     * how large the game is before the copy starts.
     *
     * @throws IOException if the file is not an Xbox image, is truncated, or holds no game
     */
    static Inspection inspect(FileChannel source) throws IOException {
        long partition = findPartition(source);
        ByteBuffer root = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN);
        readFully(source,
                  partition + (long) DESCRIPTOR_SECTOR * SECTOR_SIZE + ROOT_SECTOR_OFFSET, root);
        root.flip();
        long rootSector = Integer.toUnsignedLong(root.getInt());
        long rootSize = Integer.toUnsignedLong(root.getInt());
        if (rootSize < ENTRY_HEADER_SIZE || rootSize > 32L * 1024 * 1024) {
            throw new IOException("The image's root directory is not a size an Xbox disc has.");
        }
        List<Entry> entries = readTree(source, partition, partition + rootSector * SECTOR_SIZE);
        long total = 0;
        for (Entry entry : entries) {
            total = Math.addExact(total, entry.size);
        }
        Inspection inspection = new Inspection(entries, total);
        if (!inspection.holds(REQUIRED_FILE)) {
            throw new IOException("This Xbox image has no " + REQUIRED_FILE + ": it is not a game.");
        }
        return inspection;
    }

    /** Copies every file of the inspected image under {@code targetRoot}. */
    static void extract(FileChannel source, Inspection inspection, Path targetRoot,
                        ProgressListener listener) throws IOException {
        Path root = targetRoot.toAbsolutePath().normalize();
        Files.createDirectories(root);
        ByteBuffer buffer = ByteBuffer.allocateDirect(COPY_BUFFER_SIZE);
        long copied = 0;
        for (Entry entry : inspection.entries) {
            if (isUnsafe(entry.path)) {
                throw new IOException("The image holds an unsafe path: " + entry.path);
            }
            Path target = root.resolve(entry.path).normalize();
            if (!target.startsWith(root)) {
                throw new IOException("The image holds a path outside the game folder: " + entry.path);
            }
            Path parent = target.getParent();
            if (parent != null) {
                Files.createDirectories(parent);
            }
            try (FileChannel output = FileChannel.open(target, StandardOpenOption.CREATE,
                    StandardOpenOption.WRITE, StandardOpenOption.TRUNCATE_EXISTING)) {
                long position = entry.offset;
                long remaining = entry.size;
                while (remaining > 0) {
                    int chunk = (int) Math.min(remaining, COPY_BUFFER_SIZE);
                    buffer.clear();
                    buffer.limit(chunk);
                    readFully(source, position, buffer);
                    buffer.flip();
                    while (buffer.hasRemaining()) {
                        output.write(buffer);
                    }
                    position += chunk;
                    remaining -= chunk;
                    copied += chunk;
                    listener.onProgress(copied, inspection.totalBytes, entry.path);
                }
            }
        }
    }

    /** The byte offset the game partition starts at, found by its descriptor. */
    private static long findPartition(FileChannel source) throws IOException {
        long size = source.size();
        ByteBuffer scratch = ByteBuffer.allocate(DESCRIPTOR_MAGIC.length);
        for (long candidate : PARTITION_OFFSETS) {
            long at = candidate + (long) DESCRIPTOR_SECTOR * SECTOR_SIZE;
            if (at + DESCRIPTOR_MAGIC.length <= size && descriptorAt(source, at, scratch)) {
                return candidate;
            }
        }
        // None of the known layouts: look for the descriptor itself, a sector at a time.
        long scanBytes = Math.min(size, SCAN_LIMIT);
        for (long at = 0; at + DESCRIPTOR_MAGIC.length <= scanBytes; at += SECTOR_SIZE) {
            if (descriptorAt(source, at, scratch)) {
                long candidate = at - (long) DESCRIPTOR_SECTOR * SECTOR_SIZE;
                if (candidate >= 0) {
                    return candidate;
                }
            }
        }
        throw new IOException("This file is not an Xbox 360 disc image.");
    }

    /** Whether the volume descriptor starts at {@code at}. {@code scratch} is reused between calls. */
    private static boolean descriptorAt(FileChannel source, long at, ByteBuffer scratch)
            throws IOException {
        scratch.clear();
        readFully(source, at, scratch);
        // ByteBuffer compares what remains, so the buffer is flipped back to the bytes just read.
        scratch.flip();
        return scratch.equals(ByteBuffer.wrap(DESCRIPTOR_MAGIC));
    }

    /**
     * Walks a directory table and the tables of the directories it names. An entry addresses its
     * left and right siblings by their offset into the same table, in units of 4 bytes.
     */
    private static List<Entry> readTree(FileChannel source, long partition, long rootTable)
            throws IOException {
        long size = source.size();
        List<Entry> entries = new ArrayList<>();
        ArrayDeque<Node> pending = new ArrayDeque<>();
        pending.push(new Node(rootTable, 0, ""));
        int visited = 0;

        while (!pending.isEmpty()) {
            if (++visited > MAX_ENTRIES) {
                throw new IOException("The image's directory tree is larger than any Xbox game's.");
            }
            Node node = pending.pop();
            long at = node.table + node.offset;
            if (at < 0 || at + ENTRY_HEADER_SIZE > size) {
                throw new IOException("The image's directory ends early.");
            }
            ByteBuffer header = ByteBuffer.allocate(ENTRY_HEADER_SIZE).order(ByteOrder.LITTLE_ENDIAN);
            readFully(source, at, header);
            header.flip();
            int left = Short.toUnsignedInt(header.getShort());
            int right = Short.toUnsignedInt(header.getShort());
            long sector = Integer.toUnsignedLong(header.getInt());
            long length = Integer.toUnsignedLong(header.getInt());
            int attributes = Byte.toUnsignedInt(header.get());
            int nameLength = Byte.toUnsignedInt(header.get());
            if (nameLength == 0 || nameLength > MAX_NAME_LENGTH) {
                throw new IOException("The image's directory holds an entry without a usable name.");
            }
            ByteBuffer nameBuffer = ByteBuffer.allocate(nameLength);
            readFully(source, at + ENTRY_HEADER_SIZE, nameBuffer);
            String name = new String(nameBuffer.array(), StandardCharsets.UTF_8);
            if (name.isEmpty() || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.equals(".")
                    || name.equals("..")) {
                throw new IOException("The image's directory holds an unsafe name.");
            }

            // Pushed right first, so the left sibling is visited first: the order a listing has.
            if (right != 0) {
                pending.push(new Node(node.table, Integer.toUnsignedLong(right) * 4, node.prefix));
            }
            if (left != 0) {
                pending.push(new Node(node.table, Integer.toUnsignedLong(left) * 4, node.prefix));
            }

            String path = node.prefix + name;
            if ((attributes & DIRECTORY_ATTRIBUTE) != 0) {
                if (length != 0) {
                    long table = partition + sector * SECTOR_SIZE;
                    pending.push(new Node(table, 0, path + "/"));
                }
            } else {
                long offset = partition + sector * SECTOR_SIZE;
                if (offset < 0 || length < 0 || offset > size || length > size - offset) {
                    throw new IOException("The image's directory names a file outside the image.");
                }
                entries.add(new Entry(path, offset, length));
            }
        }
        return entries;
    }

    /**
     * Reads {@code target}'s remaining bytes at {@code position} without moving the channel, which
     * is why the source is a FileChannel; a short read is followed up.
     */
    private static void readFully(FileChannel source, long position, ByteBuffer target)
            throws IOException {
        long at = position;
        while (target.hasRemaining()) {
            int read = source.read(target, at);
            if (read < 0) {
                throw new EOFException("The image ended before the directory it describes.");
            }
            if (read == 0) {
                // Some providers (cloud or MTP documents) report a size but no bytes at a position.
                throw new IOException("This location does not let the image be read at arbitrary"
                        + " positions. Copy the ISO to the phone or a USB drive and choose it there.");
            }
            at += read;
        }
    }

    /** A path that must not be written as given: absolute, or with a component that climbs out. */
    private static boolean isUnsafe(String path) {
        if (path.isEmpty() || path.startsWith("/") || path.indexOf('\\') >= 0) {
            return true;
        }
        for (String component : path.split("/", -1)) {
            if (component.isEmpty() || component.equals(".") || component.equals("..")) {
                return true;
            }
        }
        return false;
    }
}
