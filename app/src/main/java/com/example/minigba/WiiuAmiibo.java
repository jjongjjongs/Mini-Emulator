package com.example.minigba;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.Charset;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Wii U amiibo (0.0.455): the player's own dumps (.bin, an NTAG215's 540 bytes; 532 to 572 are
 * read), kept in the app as name.bin. The game writes into that copy; orig/name.bin stays as it
 * was added, for "처음 넣은 상태로 되돌리기". The app holds no amiibo of its own.
 */
final class WiiuAmiibo {
    static final int MIN_SIZE = 532;
    static final int MAX_SIZE = 572;
    // A zip larger than this is not a set of amiibo dumps.
    private static final int MAX_ZIP = 64 * 1024 * 1024;

    /** What an import did. */
    static final class Result {
        final List<String> added = new ArrayList<>();
        int already;
        int refused;
    }

    private final File dir;
    private final File originals;

    WiiuAmiibo(File dir) {
        this.dir = dir;
        this.originals = new File(dir, "orig");
    }

    List<String> names() {
        List<String> names = new ArrayList<>();
        File[] files = this.dir.listFiles();
        if (files != null) {
            for (File file : files) {
                if (file.isFile() && file.getName().endsWith(".bin")) {
                    names.add(file.getName().substring(0, file.getName().length() - 4));
                }
            }
        }
        java.util.Collections.sort(names, String.CASE_INSENSITIVE_ORDER);
        return names;
    }

    File file(String name) {
        return new File(this.dir, name + ".bin");
    }

    private File original(String name) {
        return new File(this.originals, name + ".bin");
    }

    /** Whether a game has written into the copy since it was added. */
    boolean written(String name) {
        try {
            return !Arrays.equals(read(file(name)), read(original(name)));
        } catch (IOException e) {
            return false;
        }
    }

    /** The checks the engine makes: an NTAG215 dump set up as an amiibo. */
    static boolean isAmiibo(byte[] data) {
        return data.length >= MIN_SIZE && data.length <= MAX_SIZE
                && (data[10] & 0xFF) == 0x0F && (data[11] & 0xFF) == 0xE0
                && (data[12] & 0xFF) == 0xF1 && (data[13] & 0xFF) == 0x10 && (data[14] & 0xFF) == 0xFF && (data[15] & 0xFF) == 0xEE
                && data[524] == 0 && data[525] == 0 && data[526] == 0 && data[527] == 4
                && data[528] == 0x5F && data[529] == 0 && data[530] == 0 && data[531] == 0;
    }

    /** Adds a picked file: a dump, or a zip of them. */
    Result add(String fileName, InputStream in) throws IOException {
        Result result = new Result();
        byte[] data = readAll(in, MAX_ZIP);
        if (data.length > 4 && data[0] == 'P' && data[1] == 'K' && data[2] == 3 && data[3] == 4) {
            List<String> names = new ArrayList<>();
            List<byte[]> dumps = new ArrayList<>();
            // Names in a zip made on Korean Windows are often not UTF-8.
            try {
                result.refused = unzip(data, StandardCharsets.UTF_8, names, dumps);
            } catch (IllegalArgumentException | java.util.zip.ZipException e) {
                names.clear();
                dumps.clear();
                result.refused = unzip(data, Charset.forName("MS949"), names, dumps);
            }
            for (int k = 0; k < names.size(); k++) {
                addOne(names.get(k), dumps.get(k), result);
            }
        } else {
            addOne(fileName, data, result);
        }
        return result;
    }

    private static int unzip(byte[] data, Charset charset, List<String> names, List<byte[]> dumps) throws IOException {
        int refused = 0;
        try (ZipInputStream zip = new ZipInputStream(new ByteArrayInputStream(data), charset)) {
            ZipEntry entry;
            while ((entry = zip.getNextEntry()) != null) {
                String path = entry.getName().replace('\\', '/');
                String name = path.substring(path.lastIndexOf('/') + 1);
                if (entry.isDirectory() || name.startsWith("._") || !name.toLowerCase(java.util.Locale.ROOT).endsWith(".bin")) {
                    continue;
                }
                byte[] dump = readUpTo(zip, MAX_SIZE + 1);
                if (isAmiibo(dump)) {
                    names.add(name);
                    dumps.add(dump);
                } else {
                    refused++;
                }
            }
        }
        return refused;
    }

    private void addOne(String fileName, byte[] data, Result result) throws IOException {
        if (!isAmiibo(data)) {
            result.refused++;
            return;
        }
        for (String name : names()) {
            File original = original(name);
            if (original.isFile() && Arrays.equals(read(original), data)) {
                result.already++;
                return;
            }
        }
        String name = free(clean(fileName));
        if (!this.originals.isDirectory() && !this.originals.mkdirs()) {
            throw new IOException("저장할 폴더를 만들지 못했어요");
        }
        write(original(name), data);
        write(file(name), data);
        result.added.add(name);
    }

    /** A name fit for a file: no path characters, no extension, not empty, not too long. */
    static String clean(String fileName) {
        String name = fileName == null ? "" : fileName;
        if (name.toLowerCase(java.util.Locale.ROOT).endsWith(".bin")) {
            name = name.substring(0, name.length() - 4);
        }
        name = name.replaceAll("[\\\\/:*?\"<>|\\x00-\\x1f]", "_").trim();
        while (name.startsWith(".")) {
            name = name.substring(1).trim();
        }
        // File names hold 255 bytes; Hangul takes three each.
        if (name.length() > 60) {
            name = name.substring(0, Character.isHighSurrogate(name.charAt(59)) ? 59 : 60).trim();
        }
        return name.isEmpty() ? "amiibo" : name;
    }

    private String free(String name) {
        String candidate = name;
        for (int n = 2; file(candidate).exists() || original(candidate).exists(); n++) {
            candidate = name + " (" + n + ")";
        }
        return candidate;
    }

    /** The name it now has (a number is added when another has it), or null when it failed. */
    String rename(String from, String to) {
        String name = clean(to);
        if (name.equals(from)) {
            return from;
        }
        name = free(name);
        if (!file(from).renameTo(file(name))) {
            return null;
        }
        if (original(from).isFile() && !original(from).renameTo(original(name))) {
            //noinspection ResultOfMethodCallIgnored
            file(name).renameTo(file(from));
            return null;
        }
        return name;
    }

    void restore(String name) throws IOException {
        write(file(name), read(original(name)));
    }

    void delete(String name) {
        //noinspection ResultOfMethodCallIgnored
        file(name).delete();
        //noinspection ResultOfMethodCallIgnored
        original(name).delete();
    }

    private static byte[] read(File file) throws IOException {
        try (InputStream in = new FileInputStream(file)) {
            return readAll(in, MAX_ZIP);
        }
    }

    // Written beside and moved over, so a full disk never leaves half a file.
    private static void write(File file, byte[] data) throws IOException {
        File temp = new File(file.getPath() + ".tmp");
        try (FileOutputStream out = new FileOutputStream(temp)) {
            out.write(data);
        }
        if (!temp.renameTo(file)) {
            //noinspection ResultOfMethodCallIgnored
            temp.delete();
            throw new IOException("파일을 저장하지 못했어요");
        }
    }

    private static byte[] readAll(InputStream in, int limit) throws IOException {
        byte[] data = readUpTo(in, limit + 1);
        if (data.length > limit) {
            throw new IOException("파일이 너무 커요");
        }
        return data;
    }

    private static byte[] readUpTo(InputStream in, int limit) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buffer = new byte[16 * 1024];
        int n;
        while (out.size() < limit && (n = in.read(buffer, 0, Math.min(buffer.length, limit - out.size()))) > 0) {
            out.write(buffer, 0, n);
        }
        return out.toByteArray();
    }
}
