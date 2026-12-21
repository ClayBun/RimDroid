package com.rimdroid;

import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Pure launch-environment decisions for the RimWorld 1.7 (.NET) path, split out of ClrActivity so
 * they can be unit-tested without Android. ClrActivity applies the values with Os.setenv before
 * CoreCLR starts; the instance's own env field is applied afterwards and wins.
 */
final class ClrLaunchEnv {
    private ClrLaunchEnv() {}

    // Low-RAM mode's .NET GC settings. ConserveMemory is 0..9 in .NET (higher returns heap memory
    // to the OS more eagerly, at some CPU cost); 5 is the middle of that range. The heap hard
    // limit is a percentage of physical RAM so it scales with the phone: 50% leaves the other
    // half for Android, native code and GPU/texture memory, which live outside the GC heap.
    // A hard limit can turn memory pressure into a managed OutOfMemoryException instead of the
    // Android low-memory killer, so this is deliberately not tighter, and the mode is opt-in.
    static final String GC_CONSERVE_MEMORY = "5";
    static final String GC_HEAP_HARD_LIMIT_PERCENT = "50";

    /** Smallest texture side the Vulkan shrink takes, for a texture tier and the low-RAM switch. */
    static int texShrinkMin(int tier, boolean lowRam) {
        if (lowRam) return 256;
        return tier == InstanceSettings.TEX_ULTRA ? 512
                : tier == InstanceSettings.TEX_LOW ? 1024 : 2048;
    }

    /**
     * The instance env field (KEY=VALUE, space-separated, as in GameLauncher/NativeEngine) as an
     * ordered map: later tokens win, tokens without a key or '=' are ignored, and a value may
     * itself contain '='. Keys are trimmed; values are kept verbatim after the first '='.
     */
    static Map<String, String> parseEnvVars(String raw) {
        Map<String, String> out = new LinkedHashMap<>();
        if (raw == null) return out;
        for (String token : raw.trim().split("\\s+")) {
            int eq = token.indexOf('=');
            if (eq <= 0) continue;
            String key = token.substring(0, eq).trim();
            if (!key.isEmpty()) out.put(key, token.substring(eq + 1));
        }
        return out;
    }
}
