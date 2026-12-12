package com.example.minigba;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.CRC32;
import java.util.zip.GZIPInputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

// (0.0.440) 칩 패치: the Windows patch programs (.bat + PowerShell) some arcade translations
// come as, e.g. 테크모98 한글패치 V1.4. The .bat carries a JSON manifest: per ROM chip its
// names in the ZIP, its length, the SHA-256s of versions that already have the patch
// ("Applied") and, per known source version, the SHA-256 after the patch and a delta
// (base64 of gzip: u32 count, then count × {u32 offset, u32 length, bytes}, little endian).
// The app does what the .bat does: checks every chip, rewrites the changed ones inside the ZIP
// and checks the result. The ZIP before the first patch is kept to go back to.
// (0.0.441) A patched chip no longer matches its CRC, and engines then find it by name only.
// MAME 2003-Plus names twcup98's chips epr20819.24 / mpr20821.12…, newer sets .13 / .2…, so a
// changed chip is also stored under every other name the patch lists for it.
final class ChipPatch {
    static final int UPDATE = 0;    // a known source version: will be patched
    static final int APPLIED = 1;   // already the patched version
    static final int UNKNOWN = 2;   // a version this patch doesn't know
    static final int MISSING = 3;   // not in the ZIP (or more than one)
    static final int BAD_SIZE = 4;  // in the ZIP with another length

    private static final Pattern BLOCK = Pattern.compile("@'\\r?\\n(\\{.*?\\})\\r?\\n'@", Pattern.DOTALL);

    static final class Update {
        String after;
        String delta;
    }

    static final class Chip {
        final List<String> names = new ArrayList<>();
        long length;
        final Set<String> applied = new HashSet<>();
        final Map<String, Update> updates = new HashMap<>();
    }

    static final class Manifest {
        String name = "";
        String version = "";
        final List<Chip> chips = new ArrayList<>();

        String title() {
            return version.isEmpty() ? name : name + " V" + version;
        }
    }

    static final class Line {
        Chip chip;
        String entry;      // its name in the ZIP
        final List<String> entries = new ArrayList<>();   // every entry holding it (same CRC)
        final List<String> aliases = new ArrayList<>();   // names the patch lists that the ZIP lacks
        int state;
        String before;     // SHA-256 now
        String after;      // SHA-256 once patched
    }

    static final class Plan {
        Manifest manifest;
        final List<Line> lines = new ArrayList<>();

        int count(int state) {
            int n = 0;
            for (Line l : lines) if (l.state == state) n++;
            return n;
        }

        boolean canApply() {
            return (count(UPDATE) > 0 || missingAliases() > 0) && count(UPDATE) + count(APPLIED) == lines.size();
        }

        // Names to add for chips that already changed (a ZIP patched by 0.0.440).
        int missingAliases() {
            int n = 0;
            for (Line l : lines) if (l.state == UPDATE || l.state == APPLIED) n += l.aliases.size();
            return n;
        }
    }

    // ---- reading the .bat ----

    static Manifest parse(String text) throws IOException {
        Matcher m = BLOCK.matcher(text);
        while (m.find()) {
            String json = m.group(1);
            if (!json.contains("\"Chips\"")) continue;
            try {
                return manifest(new JSONObject(json));
            } catch (JSONException e) {
                throw new IOException("패치 정보(JSON)를 읽지 못했어요: " + e.getMessage());
            }
        }
        throw new IOException("칩 패치 프로그램이 아니에요. (패치 정보가 든 .bat이 아님)");
    }

    private static Manifest manifest(JSONObject o) throws JSONException, IOException {
        Manifest m = new Manifest();
        m.name = o.optString("Name", "칩 패치");
        m.version = o.optString("Version", "");
        JSONArray chips = o.getJSONArray("Chips");
        for (int i = 0; i < chips.length(); i++) {
            JSONObject c = chips.getJSONObject(i);
            Chip chip = new Chip();
            JSONArray names = c.getJSONArray("Names");
            for (int k = 0; k < names.length(); k++) chip.names.add(names.getString(k));
            chip.length = c.getLong("Length");
            if (chip.names.isEmpty() || chip.length <= 0 || chip.length > (64L << 20)) {
                throw new IOException("패치 정보의 칩 크기가 올바르지 않아요.");
            }
            JSONArray applied = c.optJSONArray("Applied");
            if (applied != null) {
                for (int k = 0; k < applied.length(); k++) chip.applied.add(applied.getString(k).toUpperCase(Locale.ROOT));
            }
            JSONObject updates = c.optJSONObject("Updates");
            if (updates != null) {
                for (Iterator<String> it = updates.keys(); it.hasNext(); ) {
                    String key = it.next();
                    JSONObject u = updates.getJSONObject(key);
                    Update update = new Update();
                    update.after = u.getString("After").toUpperCase(Locale.ROOT);
                    update.delta = u.getString("Delta");
                    chip.updates.put(key.toUpperCase(Locale.ROOT), update);
                }
            }
            m.chips.add(chip);
        }
        if (m.chips.isEmpty()) throw new IOException("패치할 칩이 없는 패치예요.");
        return m;
    }

    // ---- checking the ZIP ----

    static Plan check(File zip, Manifest manifest) throws IOException {
        Plan plan = new Plan();
        plan.manifest = manifest;
        try (ZipFile zf = new ZipFile(zip)) {
            for (Chip chip : manifest.chips) {
                Line line = new Line();
                line.chip = chip;
                plan.lines.add(line);
                List<ZipEntry> found = find(zf, chip);
                if (found == null) {
                    line.entry = chip.names.get(0);
                    line.state = MISSING;
                    continue;
                }
                ZipEntry entry = found.get(0);
                line.entry = entry.getName();
                Set<String> present = new HashSet<>();
                for (ZipEntry f : found) {
                    line.entries.add(f.getName());
                    present.add(base(f.getName()));
                }
                String n0 = line.entry.replace('\\', '/');
                String folder = line.entry.substring(0, n0.lastIndexOf('/') + 1);
                for (String name : chip.names) {
                    if (present.add(base(name))) line.aliases.add(folder + base(name));
                }
                byte[] bytes = read(zf, entry, chip.length);
                if (bytes == null) {
                    line.state = BAD_SIZE;
                    continue;
                }
                line.before = sha256(bytes);
                if (chip.applied.contains(line.before)) {
                    line.state = APPLIED;
                    line.after = line.before;
                } else if (chip.updates.containsKey(line.before)) {
                    line.state = UPDATE;
                    line.after = chip.updates.get(line.before).after;
                } else {
                    line.state = UNKNOWN;
                }
            }
        }
        return plan;
    }

    // The entries named as the chip (the folder in the ZIP doesn't matter): one, or several
    // copies under its other names with the same CRC and size. Null when none or they differ.
    private static List<ZipEntry> find(ZipFile zf, Chip chip) {
        Set<String> wanted = new HashSet<>();
        for (String n : chip.names) wanted.add(base(n));
        List<ZipEntry> found = new ArrayList<>();
        for (Enumeration<? extends ZipEntry> e = zf.entries(); e.hasMoreElements(); ) {
            ZipEntry entry = e.nextElement();
            if (entry.isDirectory() || !wanted.contains(base(entry.getName()))) continue;
            if (!found.isEmpty()) {
                ZipEntry first = found.get(0);
                if (first.getCrc() == -1 || first.getCrc() != entry.getCrc() || first.getSize() != entry.getSize()) return null;
            }
            found.add(entry);
        }
        return found.isEmpty() ? null : found;
    }

    private static String base(String name) {
        String n = name.replace('\\', '/');
        return n.substring(n.lastIndexOf('/') + 1).toLowerCase(Locale.ROOT);
    }

    private static byte[] read(ZipFile zf, ZipEntry entry, long length) throws IOException {
        if (entry.getSize() != -1 && entry.getSize() != length) return null;
        byte[] bytes = new byte[(int) length];
        try (InputStream in = zf.getInputStream(entry)) {
            int at = 0;
            for (int n; at < bytes.length && (n = in.read(bytes, at, bytes.length - at)) > 0; ) at += n;
            if (at != bytes.length || in.read() != -1) return null;
        }
        return bytes;
    }

    static String sha256(byte[] bytes) {
        try {
            byte[] d = MessageDigest.getInstance("SHA-256").digest(bytes);
            StringBuilder sb = new StringBuilder();
            for (byte b : d) sb.append(String.format(Locale.ROOT, "%02X", b & 0xFF));
            return sb.toString();
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    static void applyDelta(byte[] bytes, String delta) throws IOException {
        byte[] packed = android.util.Base64.decode(delta, android.util.Base64.DEFAULT);
        try (GZIPInputStream gz = new GZIPInputStream(new ByteArrayInputStream(packed));
             DataInputStream in = new DataInputStream(gz)) {
            long count = u32(in);
            if (count > bytes.length) throw new IOException("패치 데이터의 구간 수가 올바르지 않아요.");
            long end = 0;
            for (long i = 0; i < count; i++) {
                long offset = u32(in);
                long length = u32(in);
                if (offset < end || length < 1 || offset + length > bytes.length) {
                    throw new IOException("패치 데이터가 칩 범위를 벗어나요.");
                }
                in.readFully(bytes, (int) offset, (int) length);
                end = offset + length;
            }
            if (in.read() != -1) throw new IOException("패치 데이터 끝에 여분의 바이트가 있어요.");
        } catch (EOFException e) {
            throw new IOException("패치 데이터가 중간에 끊겼어요.");
        }
    }

    private static long u32(DataInputStream in) throws IOException {
        int b0 = in.readUnsignedByte(), b1 = in.readUnsignedByte(), b2 = in.readUnsignedByte(), b3 = in.readUnsignedByte();
        return (b0 | b1 << 8 | b2 << 16 | (long) b3 << 24) & 0xFFFFFFFFL;
    }

    // ---- writing ----

    static final class Result {
        final Map<Long, Long> crcs = new HashMap<>();   // a changed chip's CRC32: before → after
        int changed;
        int aliases;    // chips stored under another name too
    }

    // Writes the patched ZIP to out (every other entry as it was) and checks it.
    static Result write(File zip, Plan plan, File out) throws IOException {
        Map<String, byte[]> patched = new HashMap<>();
        Map<String, byte[]> added = new java.util.LinkedHashMap<>();
        Result result = new Result();
        try (ZipFile zf = new ZipFile(zip)) {
            for (Line line : plan.lines) {
                if (line.state != UPDATE && (line.state != APPLIED || line.aliases.isEmpty())) continue;
                ZipEntry entry = zf.getEntry(line.entry);
                byte[] bytes = entry == null ? null : read(zf, entry, line.chip.length);
                if (bytes == null || !sha256(bytes).equals(line.before)) throw new IOException(line.entry + "이(가) 확인한 뒤에 바뀌었어요.");
                if (line.state == UPDATE) {
                    long before = crc(bytes);
                    applyDelta(bytes, line.chip.updates.get(line.before).delta);
                    if (!sha256(bytes).equals(line.after)) throw new IOException("고친 칩을 확인하지 못했어요: " + line.entry);
                    result.crcs.put(before, crc(bytes));
                    for (String name : line.entries) patched.put(name, bytes);
                    result.changed++;
                }
                for (String alias : line.aliases) added.put(alias, bytes);
                result.aliases += line.aliases.size();
            }
            byte[] buffer = new byte[1 << 16];
            try (ZipOutputStream zos = new ZipOutputStream(new FileOutputStream(out))) {
                for (Enumeration<? extends ZipEntry> e = zf.entries(); e.hasMoreElements(); ) {
                    ZipEntry entry = e.nextElement();
                    ZipEntry copy = new ZipEntry(entry.getName());
                    if (entry.getTime() != -1) copy.setTime(entry.getTime());
                    zos.putNextEntry(copy);
                    byte[] data = patched.get(entry.getName());
                    if (data != null) {
                        zos.write(data);
                    } else if (!entry.isDirectory()) {
                        try (InputStream in = zf.getInputStream(entry)) {
                            for (int n; (n = in.read(buffer)) > 0; ) zos.write(buffer, 0, n);
                        }
                    }
                    zos.closeEntry();
                }
                for (Map.Entry<String, byte[]> a : added.entrySet()) {
                    zos.putNextEntry(new ZipEntry(a.getKey()));
                    zos.write(a.getValue());
                    zos.closeEntry();
                }
            }
        }
        Plan again = check(out, plan.manifest);
        for (Line line : again.lines) {
            if (line.state != APPLIED || !line.aliases.isEmpty()) throw new IOException("완성된 ZIP을 확인하지 못했어요: " + line.entry);
        }
        return result;
    }

    private static long crc(byte[] bytes) {
        CRC32 c = new CRC32();
        c.update(bytes);
        return c.getValue();
    }

    static String readText(File file) throws IOException {
        if (file.length() > (32L << 20)) throw new IOException("패치 파일이 너무 커요.");
        try (InputStream in = new java.io.FileInputStream(file)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] b = new byte[1 << 16];
            for (int n; (n = in.read(b)) > 0; ) out.write(b, 0, n);
            String text = new String(out.toByteArray(), StandardCharsets.UTF_8);
            return text.startsWith("﻿") ? text.substring(1) : text;
        }
    }
}
