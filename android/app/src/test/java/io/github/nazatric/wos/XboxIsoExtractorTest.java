package io.github.nazatric.wos;

import static org.junit.Assert.assertArrayEquals;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

import org.junit.Test;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Reads disc images this test builds itself: the layout XboxIsoExtractor expects, written out entry
 * by entry, with the files' contents known so the extraction can be compared byte for byte. Images
 * are built at the offsets the known Xbox layouts use and at one no tool is known for, so both the
 * offset table and the scan behind it are covered.
 */
public class XboxIsoExtractorTest {
    private static final int SECTOR = 2048;

    @Test
    public void extractsEveryFileByteForByte() throws IOException {
        Image image = sampleGame(0);
        Path target = Files.createTempDirectory("wos-extracted");
        long[] reported = {0};

        XboxIsoExtractor.Inspection inspection;
        try (FileChannel channel = open(image.path)) {
            inspection = XboxIsoExtractor.inspect(channel);
            XboxIsoExtractor.extract(channel, inspection, target,
                                      (copied, total, file) -> reported[0] = copied);
        }

        assertEquals(image.totalBytes, inspection.totalBytes);
        assertEquals(image.totalBytes, reported[0]);
        for (Map.Entry<String, byte[]> file : image.files.entrySet()) {
            assertArrayEquals("contents of " + file.getKey(), file.getValue(),
                              Files.readAllBytes(target.resolve(file.getKey())));
        }
        assertEquals(image.files.size(), inspection.entries.size());
        assertTrue(inspection.holds("DEFAULT.XEX"));  // the disc's case is not the host's
    }

    @Test
    public void findsTheGamePartitionBehindAVideoPartition() throws IOException {
        // 0x20600: the offset of an Xbox 360 layout's game partition behind its video partition.
        Image image = sampleGame(0x00020600L);
        Path target = Files.createTempDirectory("wos-xgd");
        try (FileChannel channel = open(image.path)) {
            XboxIsoExtractor.extract(channel, XboxIsoExtractor.inspect(channel), target,
                                     (copied, total, file) -> {});
        }
        assertArrayEquals(image.files.get("default.xex"),
                          Files.readAllBytes(target.resolve("default.xex")));
        assertArrayEquals(image.files.get("data/sub/deep.txt"),
                          Files.readAllBytes(target.resolve("data/sub/deep.txt")));
    }

    @Test
    public void findsTheGamePartitionByScanningWhenNoKnownOffsetMatches() throws IOException {
        // Not an offset any tool is known to produce: the descriptor has to be looked for.
        Image image = sampleGame(0x00008000L);
        Path target = Files.createTempDirectory("wos-scan");
        try (FileChannel channel = open(image.path)) {
            XboxIsoExtractor.extract(channel, XboxIsoExtractor.inspect(channel), target,
                                     (copied, total, file) -> {});
        }
        assertArrayEquals(image.files.get("readme.txt"),
                          Files.readAllBytes(target.resolve("readme.txt")));
    }

    @Test
    public void rejectsAFileThatIsNotAnXboxImage() throws IOException {
        Path plain = Files.createTempFile("wos-not-an-image", ".bin");
        byte[] noise = new byte[512 * 1024];
        for (int i = 0; i < noise.length; ++i) {
            noise[i] = (byte) (i * 31);
        }
        Files.write(plain, noise);
        try (FileChannel channel = open(plain)) {
            XboxIsoExtractor.inspect(channel);
            fail("a file with no descriptor was accepted");
        } catch (IOException expected) {
            assertTrue(expected.getMessage(), expected.getMessage().contains("not an Xbox 360 disc image"));
        }
    }

    @Test
    public void rejectsAnImageWithNoExecutable() throws IOException {
        Image image = sampleGame(0);
        image.files.remove("default.xex");  // a disc of something else
        image.write();
        try (FileChannel channel = open(image.path)) {
            XboxIsoExtractor.inspect(channel);
            fail("an image without default.xex was accepted");
        } catch (IOException expected) {
            assertTrue(expected.getMessage(), expected.getMessage().contains("default.xex"));
        }
    }

    @Test
    public void rejectsANameThatWouldClimbOutOfTheGameFolder() throws IOException {
        Image image = sampleGame(0);
        image.files.clear();
        image.files.put("../escape.txt", "no".getBytes(StandardCharsets.UTF_8));
        image.files.put("default.xex", "XEX2 synthetic".getBytes(StandardCharsets.UTF_8));
        image.write();
        try (FileChannel channel = open(image.path)) {
            XboxIsoExtractor.inspect(channel);
            fail("an unsafe name was accepted");
        } catch (IOException expected) {
            assertTrue(expected.getMessage(), expected.getMessage().contains("unsafe name"));
        }
    }

    @Test
    public void rejectsAnImageTruncatedInsideItsDirectory() throws IOException {
        Image image = sampleGame(0);
        image.write();
        // Cut the image short: the descriptor then names a directory that is not all there.
        byte[] whole = Files.readAllBytes(image.path);
        Path truncated = Files.createTempFile("wos-truncated", ".iso");
        // 33 sectors in: the descriptor is there, the root directory it names is not.
        Files.write(truncated, java.util.Arrays.copyOf(whole, 33 * SECTOR));
        try (FileChannel channel = open(truncated)) {
            XboxIsoExtractor.inspect(channel);
            fail("a truncated image was accepted");
        } catch (IOException expected) {
            assertNotNull(expected.getMessage());
        }
    }

    private static FileChannel open(Path path) throws IOException {
        return FileChannel.open(path, StandardOpenOption.READ);
    }

    // --- building images ---

    /**
     * A disc image with a game's shape: the executable, a readme and two folders, one nested, one
     * file large enough to span sectors. Written at {@code partitionOffset}, so the same tree can
     * sit behind a video partition or at an unknown offset.
     */
    private static final class Image {
        final Path path;
        final long partitionOffset;
        /** Path inside the game (forward slashes) to contents, in the order they are written. */
        final Map<String, byte[]> files = new LinkedHashMap<>();
        long totalBytes;

        Image(long partitionOffset) throws IOException {
            this.partitionOffset = partitionOffset;
            this.path = Files.createTempFile("wos-image", ".iso");
        }

        void write() throws IOException {
            // Directories in the order they are met: the root first, then each folder's own table.
            Map<String, Directory> directories = new LinkedHashMap<>();
            directories.put("", new Directory(""));
            for (String file : files.keySet()) {
                String folder = "";
                int cut = file.lastIndexOf('/');
                if (cut >= 0) {
                    folder = file.substring(0, cut + 1);
                }
                String built = "";
                for (String part : folder.isEmpty() ? new String[0] : folder.split("/")) {
                    built += part + "/";
                    directories.computeIfAbsent(built, Directory::new);
                }
            }
            // Every file and folder is an entry of its directory, in the order the map has them.
            for (Map.Entry<String, byte[]> file : files.entrySet()) {
                String name = file.getKey().substring(file.getKey().lastIndexOf('/') + 1);
                String folder = file.getKey().substring(0, file.getKey().length() - name.length());
                directories.get(folder).items.add(new Item(name, false));
            }
            for (Map.Entry<String, Directory> directory : directories.entrySet()) {
                if (directory.getKey().isEmpty()) {
                    continue;
                }
                String trimmed = directory.getKey().substring(0, directory.getKey().length() - 1);
                String name = trimmed.substring(trimmed.lastIndexOf('/') + 1);
                String folder = trimmed.substring(0, trimmed.length() - name.length());
                directories.get(folder).items.add(new Item(name, true));
            }

            // Directory tables first, each starting on a sector; a folder's entry in its parent
            // needs that sector, so the tables are placed before any of them is written.
            long sector = 33;
            for (Directory directory : directories.values()) {
                directory.tableSector = sector;
                directory.tableSize = 0;
                for (Item item : directory.items) {
                    item.offsetInTable = directory.tableSize;
                    directory.tableSize += align4(14 + item.name.getBytes(StandardCharsets.UTF_8).length);
                }
                sector += (directory.tableSize + SECTOR - 1) / SECTOR;
            }
            // Then the files' data, each starting on a sector too.
            Map<String, Long> fileSectors = new LinkedHashMap<>();
            for (Map.Entry<String, byte[]> file : files.entrySet()) {
                fileSectors.put(file.getKey(), sector);
                sector += (file.getValue().length + SECTOR - 1) / SECTOR;
            }

            long imageSectors = sector;
            ByteBuffer image =
                    ByteBuffer.allocate((int) (partitionOffset + imageSectors * SECTOR))
                              .order(ByteOrder.LITTLE_ENDIAN);
            long base = partitionOffset;

            // The volume descriptor, 32 sectors in: magic, then the root table's sector and size.
            image.position((int) (base + 32 * SECTOR));
            image.put("MICROSOFT*XBOX*MEDIA".getBytes(StandardCharsets.US_ASCII));
            Directory root = directories.get("");
            image.position((int) (base + 32 * SECTOR + 20));
            image.putInt((int) root.tableSector);
            image.putInt((int) root.tableSize);

            for (Directory directory : directories.values()) {
                long tableStart = base + directory.tableSector * SECTOR;
                List<Item> items = directory.items;
                for (int i = 0; i < items.size(); ++i) {
                    Item item = items.get(i);
                    byte[] name = item.name.getBytes(StandardCharsets.UTF_8);
                    long dataSector;
                    long length;
                    if (item.directory) {
                        Directory child = directories.get(directory.prefix + item.name + "/");
                        dataSector = child.tableSector;
                        length = child.tableSize;
                    } else {
                        String fullPath = directory.prefix + item.name;
                        dataSector = fileSectors.get(fullPath);
                        length = files.get(fullPath).length;
                    }
                    image.position((int) (tableStart + item.offsetInTable));
                    image.putShort((short) 0);  // no left sibling: a list, read right to right
                    image.putShort((short) (i + 1 < items.size()
                            ? items.get(i + 1).offsetInTable / 4 : 0));
                    image.putInt((int) dataSector);
                    image.putInt((int) length);
                    image.put((byte) (item.directory ? 0x10 : 0x00));
                    image.put((byte) name.length);
                    image.put(name);
                }
            }

            for (Map.Entry<String, byte[]> file : files.entrySet()) {
                image.position((int) (base + fileSectors.get(file.getKey()) * SECTOR));
                image.put(file.getValue());
                totalBytes += file.getValue().length;
            }
            Files.write(path, image.array());
        }
    }

    private static final class Directory {
        final String prefix;
        final List<Item> items = new ArrayList<>();
        long tableSector;
        long tableSize;

        Directory(String prefix) {
            this.prefix = prefix;
        }
    }

    private static final class Item {
        final String name;
        final boolean directory;
        long offsetInTable;

        Item(String name, boolean directory) {
            this.name = name;
            this.directory = directory;
        }
    }

    private static int align4(int size) {
        return (size + 3) & ~3;
    }

    private static Image sampleGame(long partitionOffset) throws IOException {
        Image image = new Image(partitionOffset);
        image.files.put("default.xex", "XEX2 synthetic executable: not a real game file"
                .getBytes(StandardCharsets.UTF_8));
        byte[] pak = new byte[3 * SECTOR + 123];
        for (int i = 0; i < pak.length; ++i) {
            pak[i] = (byte) (i * 7);
        }
        image.files.put("data/bigfile.pak", pak);
        image.files.put("data/sub/deep.txt", "nested\n".getBytes(StandardCharsets.UTF_8));
        image.files.put("readme.txt", "a readme\n".getBytes(StandardCharsets.UTF_8));
        image.write();
        return image;
    }
}
