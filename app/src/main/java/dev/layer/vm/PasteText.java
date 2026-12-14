package dev.layer.vm;

import java.nio.charset.StandardCharsets;

/** No clipboard access here. Validate a complete edit before changing the field or sending keys. */
final class PasteText {
    private PasteText() {}

    static String parameters(String original, int start, int end, String insert) {
        if (start < 0 || end < 0 || start > original.length() || end > original.length()) {
            start = 0;
            end = original.length();
        }
        String next = original.substring(0, Math.min(start, end)) + insert.replaceAll("[\\t\\r\\n]+", " ")
                + original.substring(Math.max(start, end));
        if (next.getBytes(StandardCharsets.UTF_8).length > 1600)
            throw new IllegalArgumentException("启动参数过长");
        if (next.matches("(?s).*[\\p{Cc}\\p{Cf}].*"))
            throw new IllegalArgumentException("参数含不可见控制字符");
        return next;
    }

    static String console(String text) {
        // A copied line frequently includes the terminal's line ending.
        // Never silently send Return or a sequence of control keys.
        int end = text.length();
        while (end > 0 && (text.charAt(end - 1) == '\r' || text.charAt(end - 1) == '\n'))
            --end;
        String line = text.substring(0, end);
        if (line.isEmpty() || line.length() > 512)
            throw new IllegalArgumentException("可粘贴 1–512 个字符");
        if (!line.matches("[ -~]+"))
            throw new IllegalArgumentException("请粘贴单行英文、数字或半角符号");
        return line;
    }
}
