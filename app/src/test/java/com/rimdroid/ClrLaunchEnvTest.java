package com.rimdroid;

import static org.junit.Assert.*;

import java.util.Map;
import org.junit.Test;

public class ClrLaunchEnvTest {
    @Test public void texShrinkMinFollowsTierWithoutLowRam() {
        assertEquals(2048, ClrLaunchEnv.texShrinkMin(InstanceSettings.TEX_NONE, false));
        assertEquals(1024, ClrLaunchEnv.texShrinkMin(InstanceSettings.TEX_LOW, false));
        assertEquals(512, ClrLaunchEnv.texShrinkMin(InstanceSettings.TEX_ULTRA, false));
    }

    @Test public void lowRamShrinksFrom256AtEveryTier() {
        assertEquals(256, ClrLaunchEnv.texShrinkMin(InstanceSettings.TEX_NONE, true));
        assertEquals(256, ClrLaunchEnv.texShrinkMin(InstanceSettings.TEX_LOW, true));
        assertEquals(256, ClrLaunchEnv.texShrinkMin(InstanceSettings.TEX_ULTRA, true));
    }

    @Test public void gcValuesAreInDotnetRanges() {
        int conserve = Integer.parseInt(ClrLaunchEnv.GC_CONSERVE_MEMORY);
        assertTrue(conserve >= 0 && conserve <= 9);
        int percent = Integer.parseInt(ClrLaunchEnv.GC_HEAP_HARD_LIMIT_PERCENT);
        assertTrue(percent > 0 && percent < 100);
    }

    @Test public void parseEnvVarsKeepsPairsAndLaterWins() {
        Map<String, String> env = ClrLaunchEnv.parseEnvVars(
                "DOTNET_GCConserveMemory=9  RIMDROID_TEX_SHRINK_MIN=512 DOTNET_GCConserveMemory=3");
        assertEquals(2, env.size());
        assertEquals("3", env.get("DOTNET_GCConserveMemory"));
        assertEquals("512", env.get("RIMDROID_TEX_SHRINK_MIN"));
    }

    @Test public void parseEnvVarsIgnoresJunkAndKeepsEqualsInValues() {
        Map<String, String> env = ClrLaunchEnv.parseEnvVars("junk =novalue KEY=a=b EMPTY=");
        assertEquals(2, env.size());
        assertEquals("a=b", env.get("KEY"));
        assertEquals("", env.get("EMPTY"));
        assertTrue(ClrLaunchEnv.parseEnvVars(null).isEmpty());
        assertTrue(ClrLaunchEnv.parseEnvVars("   ").isEmpty());
    }
}
