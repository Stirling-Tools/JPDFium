package stirling.software.jpdfium.util;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Lightweight parser for the simple JSON arrays returned by native bridge functions.
 *
 * Native functions return flat JSON arrays of objects with string/int/bool values.
 * This avoids pulling in a full JSON library for these trivial shapes.
 */
public final class NativeJsonParser {

    private NativeJsonParser() {}

    /**
     * Parse a JSON array of flat objects into a list of key-value maps.
     * Handles: {@code [{"start":0,"end":5,"match":"Hello"}, ...]}
     *
     * @return list of maps, one per JSON object. Values are raw strings (unquoted).
     */
    public static List<Map<String, String>> parseArray(String json) {
        List<Map<String, String>> result = new ArrayList<>();
        if (json == null || "[]".equals(json)) return result;

        int pos = 0;
        while (pos < json.length()) {
            int objStart = json.indexOf('{', pos);
            if (objStart < 0) break;
            // Skip '}' inside string values; report text may contain one.
            int objEnd = -1;
            boolean objQuotes = false;
            for (int i = objStart + 1; i < json.length(); i++) {
                char c = json.charAt(i);
                if (c == '\\' && objQuotes) {
                    i++;
                    continue;
                }
                if (c == '"') objQuotes = !objQuotes;
                else if (c == '}' && !objQuotes) {
                    objEnd = i;
                    break;
                }
            }
            if (objEnd < 0) break;

            String obj = json.substring(objStart + 1, objEnd);
            pos = objEnd + 1;

            Map<String, String> fields = new LinkedHashMap<>();
            // Hand-split on commas outside quotes: avoids per-object regex Matcher/String[] churn.
            int pairStart = 0;
            boolean inQuotes = false;
            for (int i = 0; i <= obj.length(); i++) {
                char c = i < obj.length() ? obj.charAt(i) : ',';
                if (c == '\\' && inQuotes && i + 1 < obj.length()) {
                    i++;
                    continue;
                }
                if (c == '"') inQuotes = !inQuotes;
                if ((c == ',' && !inQuotes) || i == obj.length()) {
                    String pair = obj.substring(pairStart, i);
                    pairStart = i + 1;
                    int colon = pair.indexOf(':');
                    if (colon < 0) continue;
                    String key = pair.substring(0, colon).replace("\"", "").trim();
                    String val = pair.substring(colon + 1).trim().replace("\"", "");
                    fields.put(key, val);
                }
            }
            result.add(fields);
        }
        return result;
    }

    /** Extract an int field from a single JSON object string. Returns 0 if missing. */
    public static int intField(String json, String key) {
        String needle = "\"" + key + "\":";
        int idx = json.indexOf(needle);
        if (idx < 0) return 0;
        idx += needle.length();
        int end = idx;
        while (end < json.length() && (json.charAt(end) == '-' || Character.isDigit(json.charAt(end)))) end++;
        if (end == idx) return 0;
        try {
            return Integer.parseInt(json.substring(idx, end));
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    /**
     * Parse an int field from an already-flattened object, returning 0 for a
     * missing or malformed value.
     */
    public static int intField(Map<String, String> fields, String key) {
        String value = fields.get(key);
        if (value == null) return 0;
        try {
            return Integer.parseInt(value);
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    /** Extract a long field from a single JSON object string. Returns 0 if missing. */
    public static long longField(String json, String key) {
        String needle = "\"" + key + "\":";
        int idx = json.indexOf(needle);
        if (idx < 0) return 0L;
        idx += needle.length();
        int end = idx;
        while (end < json.length() && (json.charAt(end) == '-' || Character.isDigit(json.charAt(end)))) end++;
        if (end == idx) return 0L;
        try {
            return Long.parseLong(json.substring(idx, end));
        } catch (NumberFormatException e) {
            return 0L;
        }
    }

    /** Extract a boolean field from a single JSON object string. Returns false if missing. */
    public static boolean boolField(String json, String key) {
        String needle = "\"" + key + "\":";
        int idx = json.indexOf(needle);
        return idx >= 0 && json.indexOf("true", idx + needle.length()) == idx + needle.length();
    }

    /**
     * Extract a string field from a single JSON object string, decoding JSON
     * escapes. Returns "" if missing.
     */
    public static String stringField(String json, String key) {
        String needle = "\"" + key + "\":\"";
        int idx = json.indexOf(needle);
        if (idx < 0) return "";
        StringBuilder out = new StringBuilder();
        boolean escaped = false;
        for (int i = idx + needle.length(); i < json.length(); i++) {
            char c = json.charAt(i);
            if (escaped) {
                switch (c) {
                    case 'n' -> out.append('\n');
                    case 'r' -> out.append('\r');
                    case 't' -> out.append('\t');
                    case 'b' -> out.append('\b');
                    case 'f' -> out.append('\f');
                    case 'u' -> {
                        if (i + 4 < json.length()) {
                            try {
                                out.append((char) Integer.parseInt(json.substring(i + 1, i + 5), 16));
                                i += 4;
                            } catch (NumberFormatException e) {
                                out.append("\\u");
                            }
                        } else {
                            out.append("\\u");
                        }
                    }
                    default -> out.append(c);
                }
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                return out.toString();
            } else {
                out.append(c);
            }
        }
        return out.toString();
    }
}
