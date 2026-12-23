package com.rimdroid;

import java.util.regex.Pattern;

/**
 * Redacts credentials, tokens, emails, and obvious personal identifiers from diagnostic logs and
 * exported bug-report text. Never mutates runtime environment variables or game files on disk.
 */
public final class LogRedactor {
    private static final Pattern KV_SECRET = Pattern.compile(
            "(?i)\\b((?:[a-z0-9_.-]*?(?:password|passwd|pwd|secret|token|apikey|api_key|auth|bearer|cookie|session_?key|sentry_?key|private_?key|access_?key))[a-z0-9_.-]*)"
                    + "(\\s*[=:]\\s*)(?:\"[^\"]*\"|'[^']*'|[^\\s,;\"&]+)");

    private static final Pattern BEARER = Pattern.compile(
            "(?i)\\b(Bearer|Basic)\\s+[A-Za-z0-9._~+/=-]+");

    private static final Pattern EMAIL = Pattern.compile(
            "\\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\\.[A-Za-z]{2,}\\b");

    private static final Pattern SENSITIVE_ENV_KEY = Pattern.compile(
            "(?i).*(PASSWORD|PASSWD|TOKEN|SECRET|API_?KEY|AUTH|COOKIE|PRIVATE_?KEY|SESSION_?KEY|CREDENTIAL).*");

    private LogRedactor() {}

    /** Redacts secret key/value pairs, Bearer/Basic auth headers, and email addresses. */
    public static String redact(String input) {
        if (input == null || input.isEmpty()) return input;
        // Bearer/Basic first: a key=value pass would otherwise mask only the "Bearer" word
        // and leave the credential token behind.
        String s = BEARER.matcher(input).replaceAll("$1 [REDACTED]");
        s = KV_SECRET.matcher(s).replaceAll("$1$2[REDACTED]");
        s = EMAIL.matcher(s).replaceAll("[REDACTED_EMAIL]");
        return s;
    }

    /** True if an environment-variable key looks sensitive (its value must never be logged). */
    public static boolean isSensitiveKey(String key) {
        return key != null && SENSITIVE_ENV_KEY.matcher(key).matches();
    }

    /** Redacts a space-separated KEY=VALUE env string for report.txt / launch headers. */
    public static String redactEnvList(String raw) {
        if (raw == null || raw.trim().isEmpty()) return "";
        StringBuilder out = new StringBuilder();
        for (String token : raw.trim().split("\\s+")) {
            if (out.length() > 0) out.append(' ');
            int eq = token.indexOf('=');
            if (eq > 0) {
                String k = token.substring(0, eq);
                if (isSensitiveKey(k)) {
                    out.append(k).append("=[REDACTED]");
                    continue;
                }
            }
            out.append(redact(token));
        }
        return out.toString();
    }
}
