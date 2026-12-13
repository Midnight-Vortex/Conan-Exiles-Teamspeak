/* Unit tests for src/core/proximity/occlusion.c (PROTOTYPE, branch
   test/occlusion-prototype). Build/run: bash tests/run_tests.sh.

   Semantics under test (occlusion.h):
   - "OCC=<cid>:<pct>;..." parsing, clamping 0..100, bounds on client id,
     -1 when the key is missing (= no opt-in),
   - values go stale after OCCLUSION_STALE_MS,
   - occlusion_apply lowers gain + cutoff monotonically and never raises cutoff,
   - probe list: Unreal axes in cm, nearest first, range + count limits. */

#include "core/proximity/occlusion.h"
#include "core/proximity/player_table.h"
#include "core/proximity/talk_state.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int probe_count(const char* buf);

/* player_table.c / proximity_math.c log through the plugin log module — stub
   both for the host build (the suite did not link without them). */
void log_debug(const char* fmt, ...) {
    (void)fmt;
}
void log_write(const char* fmt, ...) {
    (void)fmt;
}

static int g_failures = 0;

#define CHECK(cond, name) do { \
    if (cond) { printf("  OK   %s\n", name); } \
    else { printf("  FAIL %s\n", name); g_failures++; } \
} while (0)

static int feq(float a, float b) {
    return fabsf(a - b) < 1e-4f;
}

static void test_parse(void) {
    occlusion_clear();
    const unsigned long long now = 100000ULL;
    CHECK(occlusion_store_from_text("SEQ=1 X=1 Y=2 Z=3 YAW=0", now) == -1, "no OCC key -> -1");
    CHECK(occlusion_store_from_text("SEQ=1 X=1 Y=2 Z=3 YAW=0 OCC=", now) == 0, "empty OCC -> opt-in, 0 stored");
    CHECK(occlusion_store_from_text("SEQ=1 X=1 OCC=12:80;15:0;20:250;0:50;70000:40;7:-5", now) == 4,
        "4 valid ids stored (0 and 70000 rejected)");
    CHECK(feq(occlusion_get(12, now), 0.80f), "cid 12 = 0.80");
    CHECK(feq(occlusion_get(15, now), 0.0f), "cid 15 = 0");
    CHECK(feq(occlusion_get(20, now), 1.0f), "cid 20 clamped to 1.0");
    CHECK(feq(occlusion_get(7, now), 0.0f), "cid 7 negative clamped to 0");
    CHECK(feq(occlusion_get(99, now), 0.0f), "unknown cid = 0");
    CHECK(occlusion_store_from_text("OCC=30:55,5;31:10", now) == 2, "decimal tail tolerated");
    CHECK(feq(occlusion_get(30, now), 0.55f) && feq(occlusion_get(31, now), 0.10f), "decimal tail values");
    CHECK(occlusion_store_from_text("OCC=abc", now) == 0, "garbage after OCC -> 0");
    CHECK(occlusion_store_from_text("OCC=9999:40;65535:60", now) == 2, "099: high 16-bit ids are stored too");
    CHECK(feq(occlusion_get(9999, now), 0.40f) && feq(occlusion_get(65535, now), 0.60f), "099: high ids read back");
}

static void test_stale(void) {
    occlusion_clear();
    occlusion_store_from_text("OCC=40:60", 5000ULL);
    CHECK(feq(occlusion_get(40, 5000ULL + OCCLUSION_STALE_MS), 0.60f), "fresh at stale limit");
    const unsigned long long mid = 5000ULL + (OCCLUSION_STALE_MS + OCCLUSION_HOLD_END_MS) / 2;
    CHECK(feq(occlusion_get(40, mid), 0.30f), "112: halfway through the fade -> half the value");
    CHECK(feq(occlusion_get(40, 5000ULL + OCCLUSION_HOLD_END_MS), 0.0f), "112: gone at the end of the fade");
    CHECK(feq(occlusion_get(40, 4990ULL), 0.60f), "112: a tick newer than the reader's clock counts as fresh");
    /* 112: a client that left must not leave its value to a reused ID */
    occlusion_store_from_text("OCC=41:80", 5000ULL);
    occlusion_forget_client(41, 5000ULL);
    CHECK(feq(occlusion_get(41, 5000ULL), 0.0f), "112: forget_client drops the value");
    CHECK(feq(occlusion_get(40, 5000ULL), 0.60f), "112: forget_client leaves other clients alone");
    occlusion_store_from_text("OCC=41:80;40:70", 5100ULL);
    CHECK(feq(occlusion_get(41, 5100ULL), 0.0f) && feq(occlusion_get(40, 5100ULL), 0.70f),
        "112: a late reply for the forgotten ID is dropped, others are stored");
    occlusion_store_from_text("OCC=41:30", 5600ULL);
    CHECK(feq(occlusion_get(41, 5600ULL), 0.30f), "112: 500 ms later the (new) client is stored again");
    occlusion_forget_client(0, 5000ULL);
    occlusion_forget_client(OCCLUSION_MAX_CLIENT_ID, 5000ULL);
    /* tick wrap: stored just before the 32-bit ms counter wraps, read just after */
    occlusion_clear();
    occlusion_store_from_text("OCC=42:50", 0xFFFFFF00ULL);
    CHECK(feq(occlusion_get(42, 0x100000010ULL), 0.50f), "112: fresh across the 32-bit tick wrap");
}

static void test_apply(void) {
    float g = 0.8f, c = 19000.0f;
    occlusion_apply(0.0f, 1.0f, &g, &c);
    CHECK(feq(g, 0.8f) && feq(c, 19000.0f), "occ 0 is a no-op");

    g = 1.0f; c = 19000.0f;
    occlusion_apply(1.0f, 1.0f, &g, &c);
    CHECK(feq(g, OCCLUSION_FULL_GAIN), "occ 1 -> full gain multiplier");
    CHECK(fabsf(c - OCCLUSION_FULL_CUTOFF) < 1.0f, "occ 1 -> full cutoff");

    float g5 = 1.0f, c5 = 19000.0f;
    occlusion_apply(0.5f, 1.0f, &g5, &c5);
    CHECK(g5 < 1.0f && g5 > OCCLUSION_FULL_GAIN, "occ 0.5 gain between");
    CHECK(c5 < 19000.0f && c5 > OCCLUSION_FULL_CUTOFF, "occ 0.5 cutoff between");

    g = 1.0f; c = 500.0f;
    occlusion_apply(0.3f, 1.0f, &g, &c);
    CHECK(feq(c, 500.0f), "never raises an already lower cutoff");
}

/* 069: OcclusionIntensity scales the dB loss; 100 % keeps the 8.0.8 curve. */
static void test_strength(void) {
    float g = 1.0f, c = 19000.0f;
    occlusion_apply(1.0f, 0.0f, &g, &c);
    CHECK(feq(g, 1.0f) && feq(c, 19000.0f), "strength 0 is a no-op");

    float ga = 1.0f, ca = 19000.0f, gb = 1.0f, cb = 19000.0f;
    occlusion_apply(0.7f, 1.0f, &ga, &ca);
    gb = 1.0f - 0.7f * (1.0f - OCCLUSION_FULL_GAIN);
    cb = 19000.0f * powf(OCCLUSION_FULL_CUTOFF / 19000.0f, 0.7f);
    CHECK(ga == gb && ca == cb, "strength 1 is bit-identical to the 8.0.8 formula");

    g = 1.0f; c = 19000.0f;
    occlusion_apply(1.0f, 2.0f, &g, &c);
    CHECK(feq(g, OCCLUSION_FULL_GAIN * OCCLUSION_FULL_GAIN), "strength 2 -> twice the dB loss (-24 dB)");
    CHECK(feq(c, OCCLUSION_MIN_CUTOFF), "strength 2 -> cutoff clamped at the minimum");

    float gh = 1.0f, ch = 19000.0f;
    occlusion_apply(1.0f, 1.25f, &gh, &ch);
    CHECK(gh < OCCLUSION_FULL_GAIN && ch < OCCLUSION_FULL_CUTOFF && ch > OCCLUSION_MIN_CUTOFF,
        "strength 1.25 -> stronger than 100 %, cutoff above the minimum");

    occlusion_set_intensity(150.0f);
    CHECK(feq(occlusion_get_strength(), 1.5f), "intensity 150 -> strength 1.5");
    occlusion_set_intensity(999.0f);
    CHECK(feq(occlusion_get_strength(), OCCLUSION_INTENSITY_MAX / 100.0f), "intensity clamped to max");
    occlusion_set_intensity(-5.0f);
    CHECK(feq(occlusion_get_strength(), 0.0f), "negative intensity -> 0");
    occlusion_set_intensity((float)OCCLUSION_INTENSITY_DEFAULT);
    CHECK(feq(occlusion_get_strength(), 1.0f), "default intensity -> strength 1");
}

static void test_probes(void) {
    player_table_clear();
    /* plugin coords: meters, Y-up */
    player_table_put(11, "far", 100.0f, 0.0f, 0.0f, 30.0f, NULL);   /* 100 m: out of range */
    player_table_put(12, "near", 3.0f, 1.5f, 4.0f, 30.0f, NULL);    /* 5 m */
    player_table_put(13, "mid", 10.0f, 0.0f, 0.0f, 30.0f, NULL);    /* 10 m */
    char buf[640];
    const int n = occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, 100000ULL);
    CHECK(n > 0, "probe json written");
    CHECK(strcmp(buf, "{\"ok\":true,\"probe\":\"12,300,400,150;13,1000,0,0\"}") == 0,
        "nearest first, UE axes (X, Y=plugin Z, Z=plugin Y) in cm, far one dropped");
    printf("       %s\n", buf);

    player_table_clear();
    for (int i = 0; i < 40; i++) {
        player_table_put((unsigned short)(100 + i), "p", (float)(40 - i), 0.0f, 0.0f, 30.0f, NULL);
    }
    occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, 100000ULL);
    CHECK(probe_count(buf) == OCCLUSION_MAX_PROBES, "probe count capped");
    CHECK(strstr(buf, "\"139,100,0,0") != NULL, "closest (1 m) is first");

    CHECK(occlusion_format_probes(buf, 16, 0.0f, 0.0f, 0.0f, 100000ULL) == 0, "too small buffer -> 0");
}

/* Number of entries in a probe reply (0 for an empty list). */
static int probe_count(const char* buf) {
    const char* p = strstr(buf, "\"probe\":\"");
    if (!p) {
        return -1;
    }
    p += 9;
    if (*p == '"') {
        return 0;
    }
    int count = 1;
    for (; *p && *p != '"'; p++) {
        if (*p == ';') {
            count++;
        }
    }
    return count;
}

/* 1 when client ID cid is listed in the probe reply. */
static int probe_has(const char* buf, unsigned cid) {
    char key[16];
    const char* p = strstr(buf, "\"probe\":\"");
    if (!p) {
        return 0;
    }
    p += 9;
    snprintf(key, sizeof(key), "%u,", cid);
    const size_t len = strlen(key);
    while (*p && *p != '"') {
        if (strncmp(p, key, len) == 0) {
            return 1;
        }
        while (*p && *p != ';' && *p != '"') {
            p++;
        }
        if (*p == ';') {
            p++;
        }
    }
    return 0;
}

/* 112: hear-range filter, talkers first, 16 worst-case entries fit in 640 B. */
static void test_probe_selection(void) {
    occlusion_clear();
    talk_state_clear();
    player_table_clear();
    char buf[640];
    const unsigned long long now = 200000ULL;

    /* Hear range = voice distance (clamped to the cap) + bonus + 10 m margin. */
    occlusion_set_hear_params(0.0f, 5.0f);
    player_table_put(51, "w", 16.0f, 0.0f, 0.0f, 2.5f, NULL);  /* whisper 2.5 + 5 + 10 = 17.5 m */
    player_table_put(52, "w", 19.0f, 0.0f, 0.0f, 2.5f, NULL);  /* beyond 17.5 m */
    player_table_put(53, "s", 70.0f, 0.0f, 0.0f, 60.0f, NULL); /* shout 60 + 15 = 75 m (> old 60 m) */
    player_table_put(54, "x", 70.0f, 0.0f, 0.0f, 1000.0f, NULL);
    occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, now);
    CHECK(probe_has(buf, 51) && !probe_has(buf, 52), "112: whisperer listed inside, dropped outside his hear range");
    CHECK(probe_has(buf, 53), "112: a shouter at 70 m is probed (old rule stopped at 60 m)");
    occlusion_set_hear_params(30.0f, 5.0f);
    occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, now);
    CHECK(!probe_has(buf, 54) && !probe_has(buf, 53), "112: announced distance is clamped to the hub cap (30 + 15 m)");

    /* 30 players at 1..30 m, all audible; the three farthest are talking. */
    player_table_clear();
    occlusion_set_hear_params(0.0f, 0.0f);
    for (int i = 0; i < 30; i++) {
        player_table_put((unsigned short)(200 + i), "p", (float)(i + 1), 0.0f, 0.0f, 50.0f, NULL);
    }
    for (int i = 27; i < 30; i++) {
        talk_state_set((unsigned)(200 + i), 1, 0);
        talk_state_note_voice((unsigned)(200 + i), now);
    }
    occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, now);
    CHECK(probe_count(buf) == OCCLUSION_MAX_PROBES, "112: 30 candidates -> 16 probes");
    CHECK(strstr(buf, "\"probe\":\"227,2800,0,0;228,2900,0,0;229,3000,0,0;200,100,0,0") != NULL,
        "112: talkers lead the list (fan in the mod), then the rest nearest first");
    talk_state_set(229, 0, 0); /* TS says stopped; the others' voice is 260 ms old */
    occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, now + TALK_VOICE_HOLD_MS + 10);
    CHECK(strstr(buf, "\"probe\":\"227,2800,0,0;228,2900,0,0;229,3000,0,0;200,") != NULL,
        "112: just stopped talking (< 2 s) still leads, nearest of them first");
    talk_state_clear();

    /* Reserved slots: 25 talkers (all overdue) + 5 silent players. */
    player_table_clear();
    for (int i = 0; i < 30; i++) {
        player_table_put((unsigned short)(300 + i), "p", (float)(i + 1), 0.0f, 0.0f, 50.0f, NULL);
        if (i < 25) {
            talk_state_set((unsigned)(300 + i), 1, 0);
            talk_state_note_voice((unsigned)(300 + i), now);
        }
    }
    occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, now);
    int silentListed = 0;
    for (int i = 25; i < 30; i++) {
        silentListed += probe_has(buf, (unsigned)(300 + i));
    }
    CHECK(silentListed == OCCLUSION_SILENT_SLOTS, "112: 25 talkers cannot take the slots kept for silent players");
    talk_state_clear();

    /* A broken voice distance (NaN) must not crash or drop the player. */
    player_table_clear();
    player_table_put(60, "n", 5.0f, 0.0f, 0.0f, NAN, NULL);
    occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, now);
    CHECK(probe_has(buf, 60), "112: NaN voice distance -> treated as the 100 m cap");

    /* Worst case bytes: 5-digit IDs, 8-character coordinates. */
    player_table_clear();
    for (int i = 0; i < 20; i++) {
        player_table_put((unsigned short)(65500 + i), "p", -99990.0f - (float)i, -99990.0f, -99990.0f, 50.0f, NULL);
    }
    const int n = occlusion_format_probes(buf, (int)sizeof(buf), -99990.0f, -99990.0f, -99990.0f, now);
    CHECK(n > 0 && n < (int)sizeof(buf) && probe_count(buf) == OCCLUSION_MAX_PROBES
        && strcmp(buf + n - 2, "\"}") == 0, "112: 16 worst-case entries fit into 640 bytes");
    printf("       %d bytes\n", n);
    player_table_clear();
    occlusion_clear();
}

/* 112: closed loop. Every 100 ms the plugin formats a list; the mod's results
   for exactly those players come back 100 ms later (the mod traces the whole
   list every second 20 Hz tick, doku 074, so 100 ms is the realistic round).
   Ages are measured right before each round's results arrive (worst moment). */
static void sim_crowd(const char* name, int players, int talkers, unsigned long* maxTalk, unsigned long* maxSilent) {
    static unsigned long long lastStore[OCCLUSION_MAX_CLIENT_ID];
    occlusion_clear();
    talk_state_clear();
    player_table_clear();
    occlusion_set_hear_params(0.0f, 0.0f);
    memset(lastStore, 0, sizeof(lastStore));
    for (int i = 0; i < players; i++) {
        /* everybody within 15 m (normal range 20 m) - a dense crowd */
        const float a = (float)i * 0.7f;
        const float r = 2.0f + (float)(i % 13);
        player_table_put((unsigned short)(1000 + i), "p", r * cosf(a), 0.0f, r * sinf(a), 20.0f, NULL);
    }
    for (int i = 0; i < talkers; i++) {
        talk_state_set((unsigned)(1000 + i * (players / talkers)), 1, 0);
    }
    char buf[640];
    char pending[1024] = "";
    *maxTalk = 0;
    *maxSilent = 0;
    const unsigned long long t0 = 1000000ULL;
    for (int step = 0; step < 100; step++) {
        const unsigned long long t = t0 + (unsigned long long)step * 100ULL;
        for (int i = 0; i < talkers; i++) {
            talk_state_note_voice((unsigned)(1000 + i * (players / talkers)), t);
        }
        /* Measure BEFORE this step's results arrive = the oldest a value gets. */
        if (step >= 30) {
            for (int i = 0; i < players; i++) {
                const unsigned cid = (unsigned)(1000 + i);
                const unsigned long age = lastStore[cid] ? (unsigned long)(t - lastStore[cid]) : 999999UL;
                const int talking = talkers > 0 && i % (players / talkers) == 0 && i / (players / talkers) < talkers;
                unsigned long* m = talking ? maxTalk : maxSilent;
                if (age > *m) {
                    *m = age;
                }
            }
        }
        if (pending[0]) {
            occlusion_store_from_text(pending, t);
            for (const char* p = pending + 4; *p;) {
                const unsigned cid = (unsigned)strtoul(p, NULL, 10);
                lastStore[cid] = t;
                while (*p && *p != ';') p++;
                if (*p == ';') p++;
            }
        }
        occlusion_format_probes(buf, (int)sizeof(buf), 0.0f, 0.0f, 0.0f, t);
        /* The mod answers "OCC=<cid>:50;..." for the listed players. */
        int n = snprintf(pending, sizeof(pending), "OCC=");
        const char* p = strstr(buf, "\"probe\":\"") + 9;
        while (*p && *p != '"') {
            const unsigned cid = (unsigned)strtoul(p, NULL, 10);
            n += snprintf(pending + n, sizeof(pending) - (size_t)n, "%s%u:50", n > 4 ? ";" : "", cid);
            while (*p && *p != ';' && *p != '"') p++;
            if (*p == ';') p++;
        }
    }
    printf("       %s: max age talking %lu ms, silent %lu ms\n", name, *maxTalk, *maxSilent);
    talk_state_clear();
    player_table_clear();
    occlusion_clear();
}

static void test_crowd(void) {
    unsigned long mt = 0, ms = 0;
    sim_crowd("100 silent", 100, 0, &mt, &ms);
    CHECK(ms < OCCLUSION_STALE_MS, "112: 100 silent players -> everyone refreshed within the stale limit");
    sim_crowd("8 talking + 92 silent", 100, 8, &mt, &ms);
    CHECK(mt <= 300 && ms < OCCLUSION_STALE_MS, "112: 8 talkers <= 0.3 s, 92 silent within the stale limit");
    /* Overload: talkers are served first; silent players (not audible) may age
       into the fade but must keep a value (they jump the queue once they talk). */
    sim_crowd("25 talking + 75 silent", 100, 25, &mt, &ms);
    CHECK(mt < 1000 && ms < OCCLUSION_HOLD_END_MS, "112: 25 talkers < 1 s, silent still hold a value");
    sim_crowd("50 talking + 50 silent", 100, 50, &mt, &ms);
    CHECK(mt < 1000 && ms < OCCLUSION_HOLD_END_MS, "112: 50 talkers < 1 s, silent still hold a value");
    sim_crowd("100 talking", 100, 100, &mt, &ms);
    CHECK(mt < OCCLUSION_STALE_MS, "112: 100 talkers -> everyone within the stale limit");
}

static void test_switch(void) {
    occlusion_clear();
    CHECK(!occlusion_is_enabled(), "switch default off (064)");
    occlusion_set_enabled(1);
    CHECK(occlusion_is_enabled(), "switch on");
    occlusion_store_from_text("OCC=12:80", 1000ull);
    CHECK(occlusion_get(12, 1000ull) > 0.79f, "value stored while on");
    occlusion_set_enabled(0);
    CHECK(!occlusion_is_enabled() && occlusion_get(12, 1000ull) == 0.0f, "switch off forgets values");
    /* review 2026-10-20: a store after switch-off is dropped under the writer lock */
    CHECK(occlusion_store_from_text("OCC=12:80;13:50:T:20:0,0,0", 1000ull) == 0 && occlusion_get(12, 1000ull) == 0.0f,
        "store while off is rejected");
    CHECK(occlusion_store_from_text("no occ key", 1000ull) == -1, "missing OCC key still -1 while off");
}

/* 072: v2 entries, v1 compatibility, occcfg, parameters */
static void test_v2(void) {
    occlusion_clear();
    OcclusionInfo info;
    const int n = occlusion_store_from_text(
        "X=1 OCC=21:0:N:40:0,0,0;22:55:T:100:0,0,0;23:30:D:80:1200,-340,250;24:70", 1000ULL);
    CHECK(n == 4, "v2: four entries stored (mixed with a v1 entry)");
    CHECK(occlusion_get_info(21, 1000ULL, &info) && info.kind == OCCLUSION_KIND_NONE && feq(info.amount, 0.0f)
        && feq(info.room, 0.40f), "v2 N: no occlusion, room kept for the reverb");
    CHECK(occlusion_get_info(22, 1000ULL, &info) && info.kind == OCCLUSION_KIND_TRANSMIT && feq(info.amount, 0.55f)
        && feq(info.room, 1.0f) && !info.relayValid, "v2 T: amount + room, no relay");
    CHECK(occlusion_get_info(23, 1000ULL, &info) && info.kind == OCCLUSION_KIND_DIFFRACT && feq(info.amount, 0.30f)
        && info.relayValid, "v2 D: relay valid");
    /* Unreal (1200, -340, 250) cm -> plugin x 12, y(up) 2.5, z -3.4 m */
    CHECK(feq(info.relayX, 12.0f) && feq(info.relayY, 2.5f) && feq(info.relayZ, -3.4f), "v2 D: relay converted to plugin axes");
    CHECK(occlusion_get_info(24, 1000ULL, &info) && info.kind == OCCLUSION_KIND_TRANSMIT && feq(info.amount, 0.70f)
        && feq(info.room, 0.0f), "v1 entry after v2 entries -> kind T, room 0");
    CHECK(feq(occlusion_get(23, 1000ULL), 0.30f), "occlusion_get still returns the amount");

    CHECK(occlusion_store_from_text("OCC=31:40:Q:20:junk;32:10:T", 2000ULL) == 2, "unknown kind/tail skipped to ';'");
    CHECK(occlusion_get_info(32, 2000ULL, &info) && info.kind == OCCLUSION_KIND_TRANSMIT && feq(info.amount, 0.10f),
        "entry after a malformed tail still parsed");
    CHECK(occlusion_store_from_text("OCC=33:20:D:150:1,2", 2000ULL) == 1
        && occlusion_get_info(33, 2000ULL, &info) && !info.relayValid && feq(info.room, 1.0f),
        "incomplete relay -> not valid, room clamped to 100");
    CHECK(occlusion_get_info(22, 1000ULL + OCCLUSION_STALE_MS + 1, &info) && info.kind == OCCLUSION_KIND_TRANSMIT
        && info.amount < 0.55f && info.amount > 0.54f, "112: just past the stale limit -> still there, fading");
    CHECK(!occlusion_get_info(22, 1000ULL + OCCLUSION_HOLD_END_MS, &info) && info.kind == OCCLUSION_KIND_NONE,
        "112: at the end of the fade -> zeroed info");

    char buf[256] = "{\"ok\":true,\"probe\":\"5,1,2,3\"}";
    occlusion_set_mod_params(NULL);
    CHECK(occlusion_append_cfg_json(buf, (int)sizeof(buf))
        && strcmp(buf, "{\"ok\":true,\"probe\":\"5,1,2,3\",\"occcfg\":\"3,80,150,400,150,300,30,60,60,70,80,60,2,3,1\"}") == 0,
        "113: occcfg v3 appended with defaults (first 12 values unchanged, then OccWalls 3, OccSplit 1)");
    char small[40] = "{\"ok\":true,\"probe\":\"5,1,2,3\"}";
    CHECK(!occlusion_append_cfg_json(small, (int)sizeof(small)) && strcmp(small, "{\"ok\":true,\"probe\":\"5,1,2,3\"}") == 0,
        "too small buffer -> untouched");
    int v[OCCLUSION_MOD_PARAM_COUNT];
    for (int i = 0; i < OCCLUSION_MOD_PARAM_COUNT; i++) {
        v[i] = occlusion_mod_param_default(i);
    }
    v[0] = 120;
    v[11] = 4;
    v[12] = 0;
    occlusion_set_mod_params(v);
    char buf2[256] = "{\"ok\":true}";
    CHECK(occlusion_append_cfg_json(buf2, (int)sizeof(buf2)) && strstr(buf2, "\"3,120,150,") && strstr(buf2, ",60,4,0,1\"}"),
        "occcfg follows the set values");
    CHECK(occlusion_mod_param_clamp(12, 9.0) == 4 && occlusion_mod_param_clamp(13, 5.0) == 1
        && strcmp(occlusion_mod_param_name(12), "OccWalls") == 0 && strcmp(occlusion_mod_param_name(13), "OccSplit") == 0,
        "113: OccWalls 0..4, OccSplit 0..1");
    CHECK(occlusion_mod_param_clamp(0, 999.0) == 200 && occlusion_mod_param_clamp(10, 1.0) == 20
        && occlusion_mod_param_clamp(5, 33.6) == 34, "mod params clamped + rounded");
    occlusion_set_mod_params(NULL);

    occlusion_set_sound_params(800.0f, 9999.0f, -5.0f, 150.0f);
    CHECK(feq(occlusion_get_attack_ms(), 800.0f) && feq(occlusion_get_release_ms(), (float)OCCLUSION_SMOOTH_MS_MAX)
        && feq(occlusion_get_diffraction(), 0.0f) && feq(occlusion_get_reverb(), 1.5f), "sound params clamped");
    occlusion_set_sound_params((float)OCCLUSION_ATTACK_MS_DEFAULT, (float)OCCLUSION_RELEASE_MS_DEFAULT,
        (float)OCCLUSION_DIFFRACTION_DEFAULT, (float)OCCLUSION_REVERB_DEFAULT);
}


/* 113: v3 wall list -> strength multiplier for the kind-T curve. */
static void test_walls_v3(void) {
    occlusion_clear();
    occlusion_set_wall_params((float)OCCLUSION_DOOR_PCT_DEFAULT, (float)OCCLUSION_WALL_MAX_DEFAULT);
    int n = -1;
    CHECK(feq(occlusion_wall_strength("23S", &n), 1.0f) && n == 1, "113: one ordinary stone wall (23 cm) = exactly 1");
    CHECK(feq(occlusion_wall_strength("40S;99:5", &n), 1.0f) && n == 1, "113: 40 cm still 1, stops at ';'");
    CHECK(feq(occlusion_wall_strength("23S/277/23S", &n), 2.0f) && n == 2, "113: two walls with air between = 2");
    CHECK(feq(occlusion_wall_strength("19D", &n), 0.6f) && n == 1, "113: a door = OcclusionDoorPct (60 %)");
    CHECK(feq(occlusion_wall_strength("80S", &n), 1.5f) && n == 1, "113: 80 cm = one doubling over 40 cm -> 1.5");
    CHECK(feq(occlusion_wall_strength("258S", &n), 2.0f) && n == 1, "113: castle wall 258 cm -> thickness factor capped at 2");
    CHECK(feq(occlusion_wall_strength("23W", &n), 0.8f), "113: wood 0.8");
    CHECK(feq(occlusion_wall_strength("23S/50/23S/50/23S", &n), 2.5f) && n == 3, "113: three walls capped at OcclusionWallMax 250 %");
    CHECK(feq(occlusion_wall_strength("", &n), 1.0f) && n == 0, "113: empty list -> neutral 1, no walls");
    CHECK(feq(occlusion_wall_strength("abc", &n), 1.0f) && n == 0, "113: garbage -> neutral 1");
    CHECK(feq(occlusion_wall_strength("23S//23S", &n), 2.0f) && n == 2, "113: empty gap still counts the second wall");
    CHECK(feq(occlusion_wall_strength("-5S", &n), 1.0f) && n == 0, "113: a sign is malformed -> neutral");
    CHECK(feq(occlusion_wall_strength("23S/", &n), 1.0f) && n == 1, "113: trailing slash keeps the first wall");
    occlusion_set_wall_params(0.0f, 250.0f);
    CHECK(feq(occlusion_wall_strength("19D", &n), 0.0f) && n == 1, "113: OcclusionDoorPct 0 -> a door does not muffle");
    { OcclusionInfo di; occlusion_store_from_text("OCC=54:80:T:0:0,0,0:19D", 9000ULL);
      CHECK(occlusion_get_info(54, 9000ULL, &di) && di.wallCount == 1 && feq(di.wallStrength, 0.0f), "113: door at 0 % is stored as 0, not read back as 1"); }
    occlusion_set_wall_params((float)OCCLUSION_DOOR_PCT_DEFAULT, (float)OCCLUSION_WALL_MAX_DEFAULT);
    CHECK(feq(occlusion_wall_strength("23", &n), 1.0f) && n == 1, "113: no material letter = stone");
    occlusion_set_wall_params(100.0f, 400.0f);
    CHECK(feq(occlusion_wall_strength("19D", &n), 1.0f), "113: OcclusionDoorPct 100 -> a door counts as a full wall");
    CHECK(feq(occlusion_wall_strength("23S/50/23S/50/23S", &n), 3.0f), "113: OcclusionWallMax 400 -> three walls = 3");
    occlusion_set_wall_params(10.0f, 50.0f);
    CHECK(feq(occlusion_wall_strength("23S/50/23S", &n), 1.0f), "113: OcclusionWallMax never below one wall (100 %)");
    occlusion_set_wall_params((float)OCCLUSION_DOOR_PCT_DEFAULT, (float)OCCLUSION_WALL_MAX_DEFAULT);

    /* Stored per client through the OCC v3 entry. */
    OcclusionInfo info;
    CHECK(occlusion_store_from_text("OCC=51:80:T:20:0,0,0:23S/277/23S;52:80:T:20:0,0,0;53:60:T:0:0,0,0:19D", 9000ULL) == 3,
        "113: v3 entries stored (with and without wall list)");
    CHECK(occlusion_get_info(51, 9000ULL, &info) && info.wallCount == 2 && feq(info.wallStrength, 2.0f) && feq(info.amount, 0.8f),
        "113: wall list read, amount unchanged");
    CHECK(occlusion_get_info(52, 9000ULL, &info) && info.wallCount == 0 && feq(info.wallStrength, 1.0f), "113: v2 entry -> neutral 1");
    CHECK(occlusion_get_info(53, 9000ULL, &info) && info.wallCount == 1 && feq(info.wallStrength, 0.6f), "113: door entry");
    CHECK(!occlusion_get_info(99, 9000ULL, &info) && feq(info.wallStrength, 1.0f), "113: unknown client -> neutral 1");
    occlusion_forget_client(51, 9000ULL);
    CHECK(!occlusion_get_info(51, 9000ULL, &info) && info.wallCount == 0, "113: forget clears the wall data");
    occlusion_store_from_text("OCC=52:80:T:20:0,0,0:23S/50/23S", 9100ULL);
    occlusion_store_from_text("OCC=52:80:T:20:0,0,0", 9200ULL);
    CHECK(occlusion_get_info(52, 9200ULL, &info) && info.wallCount == 0 && feq(info.wallStrength, 1.0f),
        "113: a later entry without walls resets the wall data");

    /* Bit identity: one ordinary wall sounds exactly like 8.0.29. */
    float ga = 1.0f, ca = 19000.0f, gb = 1.0f, cb = 19000.0f;
    occlusion_apply(0.8f, 1.0f, &ga, &ca);
    occlusion_apply(0.8f, 1.0f * occlusion_wall_strength("23S", &n), &gb, &cb);
    CHECK(ga == gb && ca == cb, "113: one ordinary wall -> bit-identical gain and cutoff");
    float g2 = 1.0f, c2 = 19000.0f;
    occlusion_apply(0.8f, occlusion_wall_strength("23S/277/23S", &n), &g2, &c2);
    CHECK(g2 < ga && c2 <= ca, "113: two walls -> quieter and duller than one");

    /* Request size: 16 worst-case v3 entries fit the plugin's 4096-byte request. */
    char body[4096];
    int len = snprintf(body, sizeof(body), "{\"x\":-9999999,\"y\":-9999999,\"z\":-9999999,\"yaw\":359.99} OCC=");
    for (int i = 0; i < 16; i++) {
        len += snprintf(body + len, sizeof(body) - (size_t)len, "%s%d:100:T:100:-9999999,-9999999,-9999999:999S/9999/999S/9999/999S/9999/999S",
            i ? ";" : "", 65000 + i);
    }
    printf("       16 worst-case v3 entries: %d bytes\n", len);
    CHECK(len < 4096 - 400, "113: 16 worst-case v3 entries + headers stay below the 4096-byte request buffer");
    occlusion_clear();
}
/* 072 B2 + B1 */
static void test_diffraction_and_smoothing(void) {
    float g = 1.0f, c = 19000.0f;
    occlusion_apply_diffraction(1.0f, 1.0f, &g, &c);
    CHECK(feq(g, 0.7f) && fabsf(c - OCCLUSION_DIFFRACT_CUTOFF) < 1.0f, "diffraction 1/1 -> -3 dB, 2.5 kHz");
    g = 1.0f; c = 19000.0f;
    occlusion_apply_diffraction(0.0f, 1.0f, &g, &c);
    CHECK(feq(g, 1.0f) && feq(c, 19000.0f), "diffraction 0 is a no-op");
    g = 1.0f; c = 19000.0f;
    occlusion_apply_diffraction(1.0f, 3.0f, &g, &c);
    CHECK(g >= OCCLUSION_FULL_GAIN && feq(c, OCCLUSION_DIFFRACT_MIN_CUTOFF), "diffraction strength 3 -> clamped");

    occlusion_clear();
    occlusion_set_sound_params(500.0f, 250.0f, 100.0f, 100.0f);
    OcclusionInfo t = { 0.8f, OCCLUSION_KIND_TRANSMIT, 0.0f, 0, 0.0f, 0.0f, 0.0f, 1.0f, 0 };
    OcclusionInfo n = { 0.0f, OCCLUSION_KIND_NONE, 0.0f, 0, 0.0f, 0.0f, 0.0f, 1.0f, 0 };
    OcclusionSmoothed sm;
    occlusion_smooth(41, 10000ULL, &t, 0.25f, 900.0f, &sm);
    CHECK(feq(sm.gain, 0.25f) && fabsf(sm.cutoffHz - 900.0f) < 1.0f, "first call jumps to the target");
    occlusion_smooth(41, 10100ULL, &n, 1.0f, 19000.0f, &sm);
    CHECK(fabsf(sm.gain - (0.25f + 0.75f * (1.0f - expf(-100.0f / 250.0f)))) < 0.002f, "clearer -> release time constant");
    const float g1 = sm.gain;
    CHECK(sm.cutoffHz > 900.0f && sm.cutoffHz < 19000.0f, "cutoff moves on the log scale");
    occlusion_smooth(41, 10200ULL, &t, 0.25f, 900.0f, &sm);
    CHECK(fabsf(sm.gain - (g1 + (0.25f - g1) * (1.0f - expf(-100.0f / 500.0f)))) < 0.002f, "more muffled -> attack time constant");
    occlusion_smooth(41, 13000ULL, &n, 1.0f, 19000.0f, &sm);
    CHECK(feq(sm.gain, 1.0f), "after > 2 s without calls -> jumps to the target");

    OcclusionInfo d = { 0.3f, OCCLUSION_KIND_DIFFRACT, 0.5f, 1, 4.0f, 1.5f, -2.0f, 1.0f, 0 };
    occlusion_smooth(42, 20000ULL, &d, 0.9f, 4000.0f, &sm);
    CHECK(sm.relayKnown && feq(sm.relayWeight, 1.0f) && feq(sm.relayX, 4.0f) && feq(sm.relayZ, -2.0f), "D: relay weight 1, point kept");
    /* review 2026-10-20: another opening -> the relay point glides instead of jumping */
    OcclusionInfo d2 = { 0.3f, OCCLUSION_KIND_DIFFRACT, 0.5f, 1, 8.0f, 1.5f, -2.0f, 1.0f, 0 };
    occlusion_smooth(42, 20050ULL, &d2, 0.9f, 4000.0f, &sm);
    CHECK(sm.relayX > 4.0f && sm.relayX < 8.0f && feq(sm.relayZ, -2.0f), "new relay point is approached smoothly");
    occlusion_smooth(42, 20100ULL, &n, 1.0f, 19000.0f, &sm);
    CHECK(sm.relayKnown && sm.relayWeight < 1.0f && sm.relayWeight > 0.0f, "after D the direction fades back with the old point");

    OcclusionInfo in1 = { 0.0f, OCCLUSION_KIND_NONE, 1.0f, 0, 0.0f, 0.0f, 0.0f, 1.0f, 0 };
    occlusion_smooth(43, 40000ULL, &in1, 1.0f, 19000.0f, &sm);
    CHECK(feq(sm.room, 1.0f), "B4: room starts at the target");
    occlusion_smooth(43, 40100ULL, &n, 1.0f, 19000.0f, &sm);
    CHECK(sm.room < 1.0f && sm.room > 0.5f, "B4: room fades (release) instead of dropping");

    occlusion_set_sound_params(0.0f, 0.0f, 100.0f, 100.0f);
    occlusion_smooth(41, 30000ULL, &t, 0.25f, 900.0f, &sm);
    occlusion_smooth(41, 30050ULL, &n, 1.0f, 19000.0f, &sm);
    CHECK(feq(sm.gain, 1.0f), "time constants 0 -> no smoothing");
    occlusion_set_sound_params((float)OCCLUSION_ATTACK_MS_DEFAULT, (float)OCCLUSION_RELEASE_MS_DEFAULT,
        (float)OCCLUSION_DIFFRACTION_DEFAULT, (float)OCCLUSION_REVERB_DEFAULT);
    occlusion_clear();
}

int main(void) {
    printf("occlusion_test\n");
    test_switch();            /* checks the default-off state, so it runs first */
    occlusion_set_enabled(1); /* stores are only accepted while the switch is on */
    test_v2();
    test_diffraction_and_smoothing();
    test_parse();
    test_stale();
    test_apply();
    test_strength();
    test_probes();
    test_probe_selection();
    test_crowd();
    test_walls_v3();
    if (g_failures) {
        printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    printf("all checks passed\n");
    return 0;
}
